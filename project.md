# Hull

**Status:** in development; usable for testing single machines since 2026-10-22, on the terms in §12's *Adopting hull for testing*. Designed from August 2026, written from October.
**Where the work stands, 2026-11-23:** a docker machine runs the image's own init, `(init …)`, as PID 1 of a user namespace hull-agent makes in the user's container, no root, busybox init, OpenRC and sysvinit measured (§4.9); and `hull run -f Old.vmx`, `-f Old.vbox`, or an exported `.ovf` or `.ova`, runs a VMware or VirtualBox machine from its own file, as the pc class (§3.13), and `hull export --bootable` to an IMAGE ending `.ova` writes one VirtualBox imports and boots, measured with VirtualBox itself. 2026-11-22: `hull setup windows --drivers` gives Windows virtio-win's display driver from the user's own disc, its desktop following hull-gui's window, the account logging on at every boot, measured (§5.0). 2026-11-21: `hull setup msdos` installs MS-DOS from the user's boot floppy, tested on MS-DOS 4.00 built from Microsoft's MIT source; `hull setup windows` measured on Windows 11's evaluation end to end, `make check-windows` (§5.0). Before that, 2026-11-20: a passed-through PCI card sits behind a PCIe root port of its own (§4.13's PCI paragraph, from an inbox report); `(disk ...)` and `hull disk write` put a described disk onto a drive at its own size and read it back, `hull media import` describing a disk it takes apart the same way, SYSLINUX and EXTLINUX installed (§3.13); a tar's root-owned file in another group keeps its group in the store (A.3); a vm's GPIO chip and I2C bus work end to end on hull's kernel, which now has KVM for a vm in a vm (§4.13); `hull setup freedos --packages` installs FreeDOS's base packages and `hull setup reactos` installs ReactOS, both end to end in `make check-legacy` (§5.0's qemu-pc); a projection writes back and grows, its writes taken by the MiB they touched, collection format 2 (§3.13, the holder's question, built). **Folded 2026-11-19:** the holder's list of 2026-11-14 is built -- usbredir, GPIO/I2C by vhost-device, ppc64le under emu with its dropbear, dosemu2, the pc USB stick and TRIM, `hull setup windows` and `hull setup freedos` (each in its section, measured there). **Open, and waiting on:** a Windows install end to end needs a Windows ISO; macOS setup is the holder's licensing call; Win9x setup needs its media; vmware has no adapter. **Removed for disk, on claude-guidelines' maintenance request:** stale alternate `build/` directories (`dev g1 q2 q3 st bisect tsan tsan-report esp-qemu-build esp-qemu-src`, and the other account's `k try try2 v lim sanitize` by the holder), and from the user's store the tags `beerssh/check-ci-trial` and openwrt `x86-64-24.10.4`, which nothing names, then `hull gc`: 9.1G to 7.8G. The other account's `build/test/qemu/vbrrun` that tripped the shared `build/` (inbox 20261113T1230Z) is moot since one account runs here, the directory now the user's.
**Name:** Hull — the body of a vessel, which carries what is put in it. (Prior "Hull" CDP by hull.io was acquired by MessageBird in 2021 and discontinued; name considered safe for an open-source systems tool. Formerly working-titled "Crate".)

---

## 1. Motivation

Docker got the developer experience right and almost everything underneath it wrong for the long term:

- **Opaque formats.** Images are stacks of gzipped tarballs glued together by JSON manifests and a daemon-managed overlayfs graph. You cannot `ls` an image, diff two images with standard tools, dedupe files across images, or back up the store incrementally without Docker-specific tooling.
- **Root everywhere.** `dockerd` runs as root, owns a root-equivalent socket (`docker` group membership *is* root), and is a single point of failure for every container on the host.
- **Backend lock-in.** The way a machine runs (shared-kernel namespaces) is baked into the product. When you need a kernel of your own — kernel modules, a different kernel version, an init or a kernel under test — you leave the ecosystem entirely (Vagrant, raw QEMU, cloud VMs) and lose all your configuration.
- **Images where none are needed.** In the typical CI/deployment pipeline the image is pure ceremony: the build already produced the files, which get tarred into layers, pushed to a registry, pulled back down, and unpacked — five steps to move a directory. The image adds a second versioning system (with its own auth, GC policy, and layer-cache folklore) on top of the one you already have in VCS and CI artifacts.

Hull is a design for a runtime that fixes all four: a **files-first model** where a plain directory is the deployable unit and images are an optional module; a **rootless model with no privileged daemon** (the resident component is a per-user, unprivileged, socket-activated core — §2); and an **open, pluggable backend layer** where the same spec — and, crucially, the same files — runs under namespaces (`ns`), a hardware-virtualized machine (`vm`), full software emulation (`emu`), or any further engine that implements the driver interface, by changing one line.

Beneath all four sits one mechanism, Hull's core idea: **every image-shaped artifact — container image, filesystem image, disk, disc — is decomposed into plain structured files plus a verified binary patch** (§3.11). Opacity is never load-bearing; it is quarantined into patch files and measured.

**What it is for, the holder's word, 2026-10-29:** testing and simulating environments, from a single machine to large networks of them, which is testing that cannot be done any other way; and running legacy software on the system it was written for. **Not security.** Calling virtualization or emulation a trust boundary is a myth hull does not propagate: a machine shares I/O with its host -- a folder, a network, a device, and always the processor and memory -- and ways out of containers, VMs and emulators alike are found every year. In practice all three often make matters worse: one host carrying many machines is a single point of failure for all of them, and machines on one host are joined by more I/O -- virtual networks, shared storage, the runtime, hypervisor or emulator itself -- than programs on separate hardware, or even programs side by side on one computer, each as its own ordinary user rather than root. The difference is in the interfaces: an operating system's, and the line between its users, were designed for security from the start, while virtual hardware began as a copy of devices that only had to trust their own driver, and is pulled over time between that legacy, the performance asked of it, and whatever security can be fitted around the two. The part that holds is narrow, a machine given no host files and no network leaves less to reach, a guest kernel keeps some of its own faults from the host's, and it costs upkeep easily underestimated: a second system and its runtime kept patched, and settings that undo it if one is wrong. The simpler and more direct measures usually do more for less -- not running what is not trusted, a service as its own unprivileged user, software kept updated, a separate computer for what matters. So hull's design never sells a machine as a safety measure, the README says this to its readers (`cb21fe6`, `30eb89b`), and §7 is about the privilege hull itself takes, which is the security property it does have.

### Goals

1. Every on-disk artifact is inspectable with standard Unix tools.
2. Zero root privileges required for install, build, or run (given `/dev/kvm` group access for the vm class). This holds fully for native engines; adapter engines inherit the wrapped runtime's posture (dockerd's root daemon, notably) and their matrix column says so.
3. One declarative spec; an **open set** of interchangeable backends — engine *classes* ns / vm / emu, implemented by concrete engines (docker, qemu, virtualbox, vmware first; §5.0) — with explicit, plan-time-checked capability differences — never silent behavior drift — plus namespaced per-backend sections for tuning that is legitimately backend-specific.
4. Full interoperability with the OCI ecosystem at the border (pull/push any registry image).
5. Migration paths from Dockerfiles and compose files.
6. **Files first.** A plain directory is the *primary* machine source on every backend: unpack files, point the spec at the directory, run. The image store is an optional module for snapshots/signing/dedup — Hull is fully functional with it absent, and a CI/deployment pipeline never needs to touch an image, a registry, or a layer.
7. **Identical ingress.** SSH and network access to a machine work exactly the same way on every backend — same name, same address, same host key. Switching backends must never break a shell, a mount, or an IDE connection recipe.

### Non-goals (v1)

- Being a Kubernetes CRI runtime (the design keeps the door open; v1 does not walk through it).
- Windows containers.
- Swarm-style multi-host orchestration.
- Reimplementing low-level runtimes: Hull orchestrates Docker, QEMU, VirtualBox and VMware; it does not replace them. Its one runtime of its own is the chroot engine, the native ns engine (§4.8), crun having been dropped (§11.10).
- Being a security boundary, on any backend (above).

---

## 2. Architecture overview

```
        frontends: CLI · TUI · Qt/Widgets GUI
                            │  (shared encrypted protocol — per project guidelines)
              hull core (C; per-user, unprivileged, socket-activated)
                            │
        ┌───────────────────┼──────────────────────┐
        │                   │                      │
   spec compiler       sources               engine plugins (by class)
   (hull.conf →       (dir: trees, or       ┌───────────────────────┐
    ExecutionPlan)      CAS image store      │ ns:  docker → native  │
        │               + composefs)         │ vm:  qemu, virtualbox,│
        └── capability      │                │      vmware           │
            matrix check    │                │ emu: qemu (tcg)       │
                            │                │ …reserved slots       │
                            │                └───────────────────────┘
                            │                        │
                     OCI border tools          guest agent
                     (pull/push/convert)       (vsock, VM
                                                backends only)
```

Lifecycle of `hull run`:

1. Parse `hull.conf` → abstract **MachineSpec**.
2. Resolve the source: a `dir:` path is used as-is (§3.7); an image ref is resolved against the local store (pull + convert from OCI if absent).
3. **Plan:** compile MachineSpec + chosen backend into an ExecutionPlan; run every spec field through the capability matrix; refuse with a precise error if any field can't be honored on this backend.
4. **Execute:** hand the plan to the engine. Machines run as children of the per-user core (or of a generated systemd user unit) — there is no root daemon anywhere; the core is an unprivileged service belonging to the invoking user, and the CLI, TUI, and Qt GUI are peer frontends speaking the shared encrypted protocol to it (local or remote). *(The exact frontend/core split is finalized against the project guidelines — see Handoff notes.)*

The first-wave engines (docker, qemu, virtualbox, vmware — §5.0) ship with the core, but the driver interface is a stable plugin API: further engines — DOSBox, Wine, user-mode Linux, wasm runtimes — register themselves together with a capability declaration and become `(backend …)` values like any other.

---

## 3. Image store (deep dive) — an *optional module*

Read this section knowing its place: **nothing in Hull requires the store.** Dir sources (§3.7) are the primary mode and work with the store code entirely absent — the store exists for those who want snapshots, dedup across many machines, signing, and OCI interop. §3.8 describes the image-free deployment workflow that is Hull's main use case.

### 3.1 On-disk layout

Everything lives under `~/.local/share/hull/` (XDG-compliant, overridable):

```
store/
  objects/sha256/ab/abcdef…        # content-addressed regular files, mode 0444
  manifests/sha256/…               # image manifests (canonical, A.1)
  refs/
    registry.example.com/webapp/2.1 → ../manifests/sha256/…   # symlinks; tags are just symlinks
  mounts/                          # composefs images generated from manifests (cache, disposable)
machines/
  <machine-id>/
    spec.resolved.conf             # frozen copy of the spec at creation time
    upper/                         # writable layer (plain directory)
    state.conf                     # pid/cid, backend, ports, timestamps
```

`machines/` is not made yet; nothing uses it. The store is `store/store.c`.

- **`objects/` is a plain CAS:** one copy per unique file across all images; objects 0444, or 0555 if executable; written under `tmp/` and linked in, so whole or absent.
- **A manifest is the image:** Appendix A's canonical form, named by its sha256. Dedup is global, not layer-accidental.
- **Tags are symlinks**, replaced by rename. **No layer stack at rest:** layers are transport and build cache only.

| Command | Does |
|---|---|
| `hull commit DIR REF` | objects in, manifest written, ref set; mtimes do not count |
| `hull materialize REF DIR` | target absent or empty; manifest and every object checked against their names |
| `hull diff A B` | `+`/`-`/`~ path: fields` in path order, arch on its own line; exits 0/1/2 as diff(1); refuses an unordered manifest |
| `hull tag REF NEW`, `hull tag -d REF` | second ref (replaces, as docker's); `-d` leaves the manifest for gc |
| `hull manifest show REF` | A.1 view, an entry a line; `#hex#` for non-text atoms |
| `hull manifest compile [REF]` | view on stdin back to canonical bytes, stored, optionally tagged (since 2026-10-25) |
| `hull manifest composefs REF FILE` | the EROFS image, written by hull (no packaged tool) |

A ref or `sha256:HEX` names a tree; no ref may begin `sha256:`.

**Decided where Appendix A is open, each the holder's to change:**
- **owner:** a directory's user-owned file is `(owner root)`; other ids explicit. A tar's, a step's export's and `hull commit ID`'s ids are the machine's own, 0 being root (fixed 2026-11-10); only docker's trees take the user's uid as root. A step cached before the fix stays wrong until rebuilt (§3.6). An owner given back in a machine's tree keeps its file's setuid and setgid bits, which a chown clears (`hull_give_owners`, fixed 2026-12-10): until then a build step after the first, and any run of a stored tree, had `crontab`, `chage` and `ssh-agent` without theirs; a build's steps made before are not reused (their key says 2).
- **capabilities** (since 2026-12-10): a file's `security.capability`, which the user's disk cannot hold, goes the way an owner does: kept beside the tree by a pull, with its content's hash by a build's steps, and given back after the owner, a chown taking it away. Held through chroot, vm (composefs, which a stored tree is there, virtiofs and the block projection; not 9p), docker's import and btrfs; a build's `copy` from a stage keeps them, root's as docker's are, and a file a copy overwrites loses the old one's. `hull materialize` to a disk leaves them out and says so, as does a filled volume. An image pulled before has none: pull it again. Found with it: a tree with no `/proc` lost every xattr in an export, `user.*` too. Other `security.*` -- SELinux's, IMA's -- are left out and said, as the host's policy is not the machine's.
- **hardlinks** are one `reg` per path sharing an object. **Open, the holder's:** A.2's `hardlink` group cannot say which member holds the content, so sharing is lost on materialize.
- **stats:** `file_count` entries, `object_count` distinct objects, `total_size` per path. A.2's example fits none.
- **paths** must be UTF-8 (NFC unchecked); sockets and non-UTF-8 paths are left out, said. A tar's device nodes are recorded since 2026-12-10, as A.2 has them, and left out again, said, where a tree is made on the user's disk; a disk's ext4 and a composefs root have them.

**Materializing:** each path made via `openat2` beneath the target, through no symlink; `..` refused. Directories 0700, modes set last, deepest first. **The root, which no manifest entry names, is 0755** (since 2026-10-25): a 0700 root broke every non-root exec in a build step. Every path gets the user's group and its mode again, so a setgid parent's group and a chown's cleared bits do not survive. Devices, explicit owners and refused xattrs (`security.*`) are said and left.

**gc:** exclusive lock (commit and materialize take it shared); stops on an unreadable ref; takes unreached manifests, objects, checkouts and `mounts/` images, and empties `tmp/`. It does not know machines, so it takes a checkout one still runs on.

**A bare source the store holds** (J.1) is rewritten to a dir source on its checkout, with `(mutable overlay)` where none is named. `(mutable direct)` is refused. A ref the store lacks stays docker's. A checkout is `checkouts/sha256/HEX`, root 0755; `hull run` makes it, `hull plan` and `hull check` only name it.

**Composefs:** rootless EROFS cannot be mounted in a user namespace; **the holder chose FUSE, 2026-11-12**.
- **Image:** per the kernel's EROFS layout, each file a hole chunk with `trusted.overlay.metacopy` and `redirect` to its object; times 0, root 0755.
- **vm/emu** (since 2026-11-03, the holder's idea): where every possible backend is qemu's and no layers, upper, export or `(kernel image)` are named, the source is `composefs:PATH` (in `mounts/`); the guest mounts it with `lowerdir=IMAGE::OBJECTS`, upper a tmpfs. No checkout.
- **chroot** (since 2026-11-12): `engine/storefs.c`, a read-only FUSE server with no library, serving the manifest and objects; used where `/dev/fuse` opens and the root is not read-only, else the checkout. Declared emulated.
- **docker:** not hull's to give; a stored tree is imported (§4.9).

**fs-verity, `(security (verity true))`** (J.2), since 2026-11-03:
- vm/emu: the image (format 2, `mounts/HEX.2.erofs`) carries each object's digest (`engine/verity.c`); objects go on a `mke2fs -O verity` disk, attached `snapshot=on`, mounted `verity=require`.
- chroot (since 2026-11-12, the holder's word): the FUSE server hashes each file against its manifest sha256 at open and each block at read; *Input/output error* on a mismatch.
- Refused: docker, any dir source, a checkout on chroot.
- **Not in the manifest**, unlike Appendix A's `(verity …)`: the sha256 already fixes it, and writing it would change every hash. Whether to carry it is the holder's.

The section as it stood on 2026-12-01 -- the measurements, the faults that shaped it and the reasoning in full -- is in `doc/journal.md`, *§3.1 as it stood, 2026-12-01*.

### 3.2 Mounting

- **ns backend:** the manifest is compiled (once, cached in `mounts/`) into a **composefs/EROFS** image — standard, in-kernel, mountable read-only with fs-verity integrity if enabled — and mounted with the machine's `upper/` directory as an overlayfs upper layer. No custom graph driver, no daemon bookkeeping: unmount + delete the directory and the machine is gone.
- **vm backend:** the *same* composefs mount is exported into the guest over **virtiofs**. Container and VM literally see the same bytes; there is no image conversion step when switching backends.
- **emu backend:** identical to vm — QEMU TCG serves virtiofs exactly the same way; no conversion when switching. (Only engines without virtiofs — virtualbox, vmware, hyperv — need a materialized disk image: the §3.9 block projection, cached by manifest hash and shared across those engines rather than reimplemented per engine.)

### 3.3 Writable layer & snapshots

The machine's `upper/` is a plain directory — the overlayfs upper under `bind`/`passthrough` projections. Under a `block` projection (§3.9) writes land in a qcow2 overlay instead and reach the source tree only via declared `writeback`; `hull commit` on such a machine walks the overlay's filesystem rather than `upper/`. In the common case, `hull commit` walks `upper/`, hashes new files into `objects/`, and emits a new manifest — a snapshot is just another manifest, ~kilobytes. `hull diff machineA imageB` is a manifest comparison: exact, fast, and printable as a normal file list.

**`hull commit ID REF`, a running machine, since 2026-11-02 -- not by walking an upper, but as `(export PATH)` writes a machine's tree at its end.** The CLI asks the core for an exec of `(tree true)` in place of an argv, and the engine's exec, already inside the machine, writes its root as a tar on the exec's output, by `engine/tree.c`'s `hull_tree_tar_fs` on `/`, one filesystem -- its volumes, `/proc`, `/sys` and `/dev` empty mount points or out, owners as the machine sees them -- which the CLI reads into `hull_store_commit_tar`. A tar its writer did not finish is refused, so no ref is made of part of one. Why an exec and not a new engine op: an exec already has a running machine's stream, its lifetime, its window and its end, which an op off the core's loop would have to build again; and walking the upper from outside would read it with the host's owners and miss what lies in a vm's guest memory. The frontend's and the agent's `exec` say `(argv …)` or `(tree true)` at their head (`core/frontend.situ`, `agent/protocol.situ`): the first attempt, an exec the schema did not describe, was refused by the core's wire as a broken frame and dropped the connection, which the CLI could only call the core going away. `ID` is a machine where no directory of that name is there and it holds no `/`. **chroot** writes it in the exec's helper after it has joined the machine's namespaces and root; **vm and emu** in the agent, in the guest, `hull-agent` linking `tree.o`; a vm's tree holds the empty place the agent makes above an overlay for the host's module share, `lib/modules/RELEASE`, as a mount point. **docker, since the same day,** runs no exec for it, the container's programs being its own and none of hull's: the engine asks the daemon for the running container's export and filters it as `(export PATH)`'s is filtered -- docker's own files out, its three `/etc` files from the machine's trees -- on a thread of its own into a socket pair whose other end is the stream's output, the stream's end its writer's. The export holds no volume, as one filesystem leaves them out on the others. A machine of a foreign arch is committed as its arch, which the core lists with it, `(arch …)` in its `machines` entry where the plan names one, since the same day: before, it was stored as the host's unless `--arch` said otherwise, an arm64 tree labelled amd64; `--arch` still overrides, and a kept machine adopted from its saved state, which lists none, is the host's. **Measured** in `test/cli_test.sh`: a chroot machine's write in its overlay's memory committed while it runs, its volume's file not and its mount point empty, and a name no machine has refused by the exec's reason alone; in `test/qemu_test.sh`, a vm's; in `test/docker_test.sh`, a running container's write, its volume's file and docker's own files not. **Sabotage,** replayed by hand: the agent ignoring `(tree true)` refuses the vm's commit, *an exec names a command*; the CLI saying the store's echo brings back *it ends before its end*; and the writer let cross filesystems fails the commit outright, `/proc` changing under it -- so the volume case has no sabotage of its own, one filesystem being what keeps both out; and the core not listing the arch, the running arm64 machine's commit stored as amd64.

### 3.4 Garbage collection

`hull gc` computes reachability: refs → manifests → objects; everything unreachable is deleted. Because objects are immutable and mode-0444, GC is safe to run concurrently with pulls (writes land under a tempname and are hard-linked in atomically). No "dangling layer" mystery accumulation.

### 3.5 OCI interop (the border)

**Decided 2026-10-21, by the holder: `hull pull` links OpenSSL and zlib.** libssl and libcrypto give verified TLS to a registry and zlib unpacks the layers, both on every Linux host; hull owns the rest, a small HTTP/1.1 client, a JSON reader for the registry's manifests, and the tar applier with its whiteouts. Only the frontend links them; the agent stays static and untouched. Rejected: running curl and gzip, which leaves errors and streaming to a subprocess and needs both installed; and pulling through the docker daemon, which needs docker running, against the rootless aim.

**`hull load FILE [REF]`, built 2026-11-05** (`oci/pull.c`'s `hull_load`), §3.13's *OCI/docker-save tarballs*, for a host with no registry to reach: the tar of `docker save`, by its `manifest.json`, or of an OCI layout, by `index.json`, an index narrowed to linux on the host's arch as `hull pull` narrows one and a single manifest taken as it is, every blob held to the digest that names it, the layers applied and the tree committed as a pull commits one, its config's defaults its runtime and `registry` in A.5 `file/NAME`. REF is given, or the archive's tag, or `load/` and the config's digest. `docker save`'s older `ID/layer.tar` names carry no digest to hold them to. A compressed archive is refused and said. **Measured** in `test/build_test.sh` on archives `test/oci_archive.py` writes, a byte of a layer changed refused, and by hand on `docker save alpine:latest`, run on chroot.

**`hull pull IMAGE [REF]`, written 2026-10-21** (`oci/pull.c`, `oci/https.c`, `oci/json.c`, `store/unpack.c`). The image is named as docker names one, `[REGISTRY/]REPOSITORY[:TAG][@sha256:HEX]`, docker.io and `library/` where none is given, `latest` where no tag is; it is committed as REF, or as the name as given, so that `(source "alpine:3.20")` runs what `hull pull alpine:3.20` pulled, as §3.1's bare source does. **Any of docker's spellings finds it, since 2026-12-11:** `postgres:17`, `library/postgres:17` and `docker.io/library/postgres:17` are one image, and `:latest` is where no tag is (`other_spelling`, `store/store.c`), asked only where the ref as given is not there. A compose file had pulled again, 115 MB a layer, what the store held by its long name.
- **The registry** is reached by HTTPS, OpenSSL verifying the peer against the host's trust store, which `SSL_CERT_FILE` may name, and its name or address against the URL's, TLS 1.2 at least. **Plain HTTP on the loopback alone, on the holder's word, 2026-11-06,** docker's rule, every hull machine's address being there: TLS is tried first, and a peer that said nothing of TLS, neither a handshake message nor an alert, is met again in plain where the connected socket's peer is in 127.0.0.0/8 or ::1, so that no name or resolver can make it so. A peer that spoke TLS stays held to its certificate, a refused one never being a reason to try without; an address elsewhere is refused however it answers; and only a registry itself met in plain may name an `http://` URL, in a redirect or a realm, so that a registry elsewhere cannot send hull to a port on this machine. Credentials go to a plain registry as to any: nothing between can read them, and whoever holds that port is whoever holds it for docker. Only `hull pull` and `hull push` take this: a package fetch is https:// alone. **Measured** in `test/pull_test.sh`, the test's registry with no TLS: a pull by address and by `localhost`, a push, the certificate refusals unchanged on the loopback, a TLS registry's redirect to the plain port refused, and the same server on the host's other address refused; in `make check-images`, `registry:2` pushed to and pulled from with no CA. **Sabotage,** the peer test always true, the redirect test gone and the fallback after any TLS failure, each failing its case. A 401 with a Bearer challenge is answered with a token from its realm, for the scope it names, once, asked for with the user's credentials where there are any and anonymously where not; a Basic challenge is answered with the credentials themselves, sent to the registry's own host alone. A redirect is followed five deep, and the token goes only to the registry's own host, not to wherever its blobs are served from. One GET is one connection, its body framed by its length, by chunks, or by a TLS close, and refused when it ends short.
- **What is checked:** a manifest fetched by digest is that digest; the config and every layer are their digests, hashed as they come, and a layer is its declared size. A manifest fetched by tag is what TLS brought, and its digest is said. An index is narrowed to `linux` on the host's arch, by OCI's name for it, `amd64` or `arm64`, or on the one `hull pull --arch ARCH` names, since 2026-10-30, for a tree chroot runs translated (§4.4); a variant is not read. The config must be for that arch, and the stored manifest records it.
- **Layers** are gzip or plain tar; zstd and foreign layers are refused by name. Each is held under the store's `tmp/`, the store's lock shared from the first write there to the commit, so that gc waits, and applied in order into a tree beside it: every parent opened with `openat2` and `RESOLVE_IN_ROOT`, so that a layer's symlinked directory, `/lib` to `usr/lib`, is followed as the tree's own and a symlink out of it leads only inside it; a path with `..` refused; a whiteout removing what a lower layer made, an opaque one what lower layers made in its directory; ustar, GNU long names and pax headers read, a pax `SCHILY.xattr.user.*` set and any other said and left; every directory 0700 until the last layer is in, then its own mode, deepest first, so that a read-only directory can be written by a later layer; and a device said and left out.
- **What is lost, and the holder's to change:** owners. Every path is the user's, so it is committed as `(owner root)`, and a file an image gives to uid 101 is the user's like the rest; the tar's ids are not yet carried into the manifest. Not read either: zstd, a proxy, and plain HTTP.
- **Credentials, since 2026-10-21,** are the user's own, read where podman and docker keep them and in that order, the first file holding them for the registry taken: `$REGISTRY_AUTH_FILE`, `$XDG_RUNTIME_DIR/containers/auth.json`, `$XDG_CONFIG_HOME/containers/auth.json` (`~/.config`), and `$DOCKER_CONFIG/config.json` (`~/.docker`). An `auths` key names the registry by its host, its host and port, or a URL of it, and Docker Hub by any of the names it is filed under, `https://index.docker.io/v1/` among them; its `auth` is the base64 of `user:password`, sent as it is and never printed. They go to a Bearer challenge's realm when the token is asked for, as docker sends them, the realm being the registry's to name, and to the registry itself on a Basic challenge, and to no host a redirect names: a header of the caller's carrying `Authorization` is dropped once a redirect leaves the host it was meant for. A credential helper, `credsStore` or `credHelpers`, is named and not run, since it is a program; an `identitytoken` is not read. Credentials a registry refuses are said to be refused; none found is said too.
  - **Measured** in `test/pull_test.sh`, whose home is its own so that the account's files are not read: the test registry's `test/private`, whose token is given only for its credentials, refused with none, pulled with them by host and by a URL of it, refused with wrong ones, and pulled with podman's file read before docker's wrong one; `test/basic`, which asks for Basic, pulled with them and refused without; `test/hopped`, whose realm redirects to `localhost`, which refuses any request carrying credentials, pulled; a helper named; a push to a private repository; and the password and its base64 printed nowhere, and the blob host, which refuses any `Authorization`, sent none.
  - **Sabotage,** baseline first, in scratch copies: credentials kept across a redirect to another host, Basic sent to every host, URL keys unread, docker's file read before podman's, a Basic challenge refused, no credentials sent to the realm, and the helper unsaid each failed a named case. The redirected realm had no case to fail until `test/hopped` was written for it.
- **The config is A.4's runtime, and the pull is A.5's provenance, since 2026-10-21.** `Cmd`, `Entrypoint`, `Env`, `ExposedPorts`, `StopSignal`, `User`, `Volumes` and `WorkingDir` become `(runtime …)` in canonical order: the words as given, `env` sorted by name with a name given twice its last value, as docker takes it, the ports and volumes sorted, and the workdir `/` where the config names none, since the schema requires one. `(provenance (builder "hull VERSION") (oci (digests …) (registry …)))` follows A.5: the digests in the order fetched, index, manifest, config and each layer, and the registry as the image's name names it, `docker.io/library/alpine`. Provenance is part of the manifest's hash, so a pull by digest, which fetches no index, is another manifest than a pull by tag, its entries and runtime the same. `hull diff` says a runtime that differs by its keys, and a provenance that differs.
- **`hull push REF IMAGE`, written 2026-10-21** (`oci/push.c`), publishes a stored tree as a single-layer image, as the bullet above says a push re-serializes. The layer is the tar of the manifest, written by the store from the manifest and its objects, nothing materialized: entries in the manifest's order, each directory before what it holds, every mtime 0, `(owner root)` as 0:0 and explicit ids as themselves, xattrs as pax `SCHILY.xattr` records, binary as they are, a device with its numbers, and each object checked against its name as it streams; an owner of class `user`, which has no number in an image, is refused, though nothing writes one yet. It goes through zlib's gzip, whose header carries no time, so one tree is one layer digest each time it is pushed. The config is the manifest's arch and its A.4 runtime in OCI's names, its `diff_ids` the tar's hash; a tree with no runtime pushes an empty `config`. Each blob is asked for with a HEAD and sent only where the registry lacks it, a POST opening the upload and a PUT to its Location closing it with the digest; the manifest is PUT under the tag last, and the registry's digest for it, where it gives one, must be ours. A push names a tag, not a digest. The layer waits in an `O_TMPFILE` under the store's `tmp/`, with no name for gc to take. The registry's session, the token and the redirects, is `oci/remote.c`, which pull and push share, a request now taking a method and a body (`oci/https.c`), and a 307 or 308 keeping both. `engine/tree.c` writes each tar header from an entry record, which the store's layer and the docker adapter's import both use, the import's bytes unchanged.
  - **Not done:** chunked uploads, one PUT carrying the whole layer; a layer split by size, which §3.5 allows; and the original layering of a pulled image, which a push does not keep.
  - **Measured** in `test/pull_test.sh`, against the test's registry, which takes uploads, refuses a blob that is not its digest and a manifest naming a blob not there, and logs each blob it takes: the pulled image pushed, its layer read by Python's `gzip` and `tarfile`, apart from hull, every member root's at time 0, the xattr there, and the config's `diff_id` the tar's hash; the image pulled back, `hull diff` saying the provenance alone; pushed again, the same digest and no blob sent; a tree with no runtime pushed and pulled back with the workdir a pull gives; and an object altered by a byte, a push by digest, a ref not there, and an untrusted CA refused. The docker suite passes on the refactored tar writer.
  - **Sabotage,** baseline first, in scratch copies: the layer's owner the user, a time given, xattrs left out, every blob sent again, the diff_id the blob's hash, a config without the runtime, objects unchecked, a push to a digest taken, env written as names alone, and a binary pax record cut a byte short each failed a named case.
- **A machine on a stored tree takes its runtime** where it says nothing of its own: its command, the entrypoint and then the command, as docker runs them; its workdir; and each env name it does not set, so its own win, as J.1 says. They are written into the file's text with the source, so `hull plan --resolved` shows them. The image's user is taken as `(user …)` where the machine names none and it is not root, as docker runs it; the ports and volumes are advisory. A bare command is searched for in the machine's `PATH` on every engine since the same day, so `python:3.12-alpine`'s `(cmd python3)` runs on chroot with no command of the machine's own.
  - **Measured** in `test/pull_test.sh`: a config's defaults as the exact runtime, `GREETING` given twice its last, the ports out of order sorted; a config with none as `(runtime (cmd /probe) (workdir /))`; the provenance's six digests and registry; the pulled manifest verified against `manifest/manifest.situ` by `situc`; a machine naming nothing running the image's entrypoint and command in its workdir with its env, told its user is not taken; a machine's own workdir and env winning; a diff against the tree committed again saying the runtime and the provenance alone, and one against a pull by digest the provenance alone. In scratch copies, no runtime written, the env not deduplicated, the names unsorted, no workdir default, no index digest, the machine's env lost, no command given, no workdir given, the command before the entrypoint, the user unsaid and a diff blind to the runtime each failed a named case.
- **Measured by hand** against Docker Hub: `alpine:3.20`, one layer, 517 entries, and `python:3.12-alpine`, four, 3347 entries and 2041 new objects of 2088, each pulled and run on chroot, alpine's shell and `apk`, python's interpreter with its `ssl` and `sqlite3`.
- **Against a real registry, 2026-11-06, in `make check-images`:** `registry:2` as a machine of hull's, over TLS with a CA the suite makes through `SSL_CERT_FILE`. An image `hull build` made is pushed, listed by the registry, pulled back with its runtime whole, and pulled and run by docker, which printed what the build wrote, as the image's `USER`. `test/registry.py` is ours and could agree with hull's mistakes; these two owe it nothing. **Open, the holder's:** hull refuses plain HTTP even on loopback, where docker allows `127.0.0.0/8`; a local registry needs a certificate.
- **Measured** in `test/pull_test.sh`, which `make test` runs, against `test/registry.py`, a registry of the test's own over TLS with a CA the test makes, so nothing reaches the network: the token, asked for and given; each blob redirected to `localhost`, which refuses a request carrying the token; a layer in chunks; an index with another arch's manifest first; three layers, the last not compressed; and in the tree after, a file a later layer replaced and its hardlink keeping the old content, a whiteout, an opaque directory, writes through a symlinked directory and through a symlink to `/`, landing in the tree, a read-only directory written by a later layer and given its mode after, a pax long name, an xattr, and no device; the image run on chroot, its name its source; a second pull with nothing new, and one by digest giving the same tree. Refused, nothing committed and nothing left in `tmp/`: a layer that is not its digest, a symlink out written through, nothing written where it led, a `..`, zstd, an index with no platform for the arch, saying those it has, a config for another arch, a layer longer than its size, a manifest that is not its digest, a tag not there, a peer no CA trusts, a certificate for another name, and a repository that is not one. `test/json_test.c` holds 40 cases of the reader, each refusal a byte from a document it takes. fmake builds it all, finding OpenSSL and zlib itself, and the pull suite passes on its `hull` too.
  - **Sabotage,** baseline first, in scratch copies through `make test`: a layer, a manifest or a size unchecked, the token sent to any host or never asked for, chunks read as a body, the peer's name unverified, an index's first platform taken, the config's arch unchecked, parents resolved outside the tree, `..` taken, a whiteout or an opaque one ignored, an opaque one taking its own layer's paths, directory modes never given or given at once, a pax path ignored, xattrs ignored, and the JSON reader taking a trailing comma or pairing no surrogates, each failed a named case. Two first survived. Turning off OpenSSL's peer verification alone did, because the connection is also refused unless the verify result is good, so either check holds it; with both off, the untrusted CA's case fails. And an opaque whiteout taking its own layer's paths did, the test layer having none before its marker; it has one now.

- `hull pull`: fetch OCI image, apply layers in order *in memory of a scratch dir*, hash resulting files into the CAS, emit a manifest. Original OCI digests are recorded in the manifest's provenance block for supply-chain audit.
- `hull push`: re-serialize a manifest into a single-layer (or chunked-by-size) OCI image. Round-tripping is lossless for file content and metadata; by default it does not preserve the original layer structure (documented, and irrelevant to registries). Workflows that need **digest-exact** round-trip get it via the §3.11 patch model applied to OCI: a layering sidecar records layer boundaries and compression parameters, and a patch covers whatever deterministic recompression can't reproduce — the original layer digests reconstruct verifiably.
- Signature story: fs-verity digests per object + a signed manifest gives per-file integrity that OCI's per-layer signing can't express; cosign-compatible signing of the OCI export keeps the ecosystem happy.

### 3.6 Builds

`hull build` consumes a `(build …)` form (in the same file or in `hull.build.conf`):

```scheme
(build
  (base "docker.io/library/debian:13-slim")
  (steps
    (step
      (name "deps")
      (run "apt-get update && apt-get install -y --no-install-recommends python3")
      (inputs))                 ; cache key: base manifest + this command only
    (step
      (name "app")
      (copy (path (from "./src") (to "/app")))
      (run "pip install -e /app")
      (inputs "./src"))))       ; cache key includes a content hash of ./src
```

Each step runs in a throwaway machine (any backend; ns by default) and commits to a manifest. The cache key of a step is `hash(parent manifest, step definition, content hash of declared inputs)` — caching is **correct by construction**, not by Dockerfile line-order heuristics. Undeclared inputs simply aren't visible to the step (the build mount namespace only maps declared paths), which is what makes the cache sound rather than hopeful.

**`hull build [-f FILE] REF`, written 2026-10-22,** the holder having chosen to copy, run direct and commit each step. The base is a stored ref or `sha256:HEX`, a `dir:` path committed as it is, or an image ref the store has not, pulled first. Each step in order:
- **Its key** is the sha256 of the parent's manifest, the step's form in canonical bytes, and each input's digest, its `inputs` and its copies' `from`s, a directory's being its manifest, committed so that its objects are in the store, a file's its mode and bytes; with `(network true)`, the period of its `refresh` it falls in, `"7d"` by default, so a step with a network is run again once a period has passed. A step whose key the store holds, as the ref `build/cache/KEY`, is not run.
- **Its tree** is its parent materialized under the store's `tmp/`, which a hold on the store's lock keeps from gc for the whole build, its copies put in: a directory's committed tree, the directory given its source's mode, or a file, replacing what is there. Each copy's path is opened in the tree with `openat2` and `RESOLVE_IN_ROOT`, so a symlink of the parent's, `/lib` to `/usr/lib`, is followed as the tree's own, a path with `..` is refused, and one through a symlink to where the tree has nothing is refused rather than made.
- **Its run line** is `/bin/sh -c LINE`, in a machine the frontend runs as `hull run` runs one: `(source "dir:TREE") (mutable direct)`, on chroot for `ns` or no backend and on the one named otherwise; `(network none)` unless it says `(network true)`, which is the host's on chroot and the engine's own elsewhere; the parent's runtime workdir, or `/`; and the parent's runtime env, then `PATH` where it gives none, and `SOURCE_DATE_EPOCH` 0. A line that exits other than 0 fails the build, and nothing is tagged.
- **Its commit** drops what `/tmp` holds and its `discard` paths, and carries the parent's runtime, and A.5's provenance, `(build (inputs …) (parent …) (step …))` and the builder; its manifest is the cache's ref. The last step's is tagged REF.
- **A step's env and workdir, and a build's runtime, since 2026-10-22,** J.6's `step.env`, `step.workdir` and `build.runtime`, added for the Dockerfile importer the holder chose next, whose ENV, WORKDIR, CMD and ENTRYPOINT had nowhere to go. A step's env names replace its parent's runtime's for its run, its workdir is made in the tree where missing, and both are part of its form and so of its key. The build's runtime is laid over the last tree's as a manifest of the same entries and provenance with another runtime (`hull_store_with_runtime()`), not a step: nothing runs, and nothing is cached. Measured in `test/build_test.sh`: a step's env and workdir, the workdir made and written in; a build's runtime exactly as given, and a machine on the image running its command in its workdir; one laid over a base that has one, env merged, `(cmd)` clearing, ports joined and the workdir kept, the manifest still the schema's by `situc`. In scratch copies, a step's env lost, its workdir lost or not made, the build's runtime not laid, the base's env lost, the ports not joined, and an empty `(cmd)` kept each failed a named case; the base's env first survived, the build overriding the one name the base had, and the base now has one the build does not.
- **`hull build --check`, written the same day,** is Appendix E's reproducibility test: every step run twice from the base, the cache read by neither pass, and each step's two manifests compared. The first that differs is named, with both digests and `hull diff`'s lines between them, a step with a network said to be one Appendix E does not expect to reproduce, and the build exits 1 with nothing tagged; one whose every step matched says so and is tagged. The probe gained `stamp PATH`, the time to the nanosecond, as the step the suite's check must catch. In scratch copies, the cache read in a check, one pass alone, and the passes not compared each failed a named case.
- **Where it parts from Appendix E,** and the holder's to change: the parent's tree is a writable copy, not a read-only composefs mount with an overlay, and a copy is put in the tree, not bind-mounted from a staging snapshot, being part of what the step commits, as a `COPY` is. `/proc` and `/dev` are what the chroot engine gives a machine, `/dev` its own since 2026-10-23 (§4.8). Steps on a vm and under emu, networked and not, on a pulled base with an env and a workdir (`httpd:alpine`), were tried 2026-12-11: owners, setuid and links kept, the env and workdir the base's. The cache's refs, `build/cache/…`, are listed by `hull images` with the rest.
- **Measured** in `test/build_test.sh`, which `make test` runs, on chroot, the probe standing for `/bin/sh` as `probe STEP …`: three steps, writing, copying a directory and a file, and dialling the host with and without a network; the tree after, the writes and copies in it, the copied directory its source's mode, `/tmp` emptied and kept, a discard dropped; the built manifest verified against `manifest/manifest.situ` by `situc`, its provenance the step's; built again with the pure steps cached, and past the refresh period the network step alone run again; an input changed, its step and those after run, and a step's line changed, it and those after; `--check` of the suite's build, every step run twice uncached and reproducible, and of one that stamps the time, its stamping step named, its `~ stamp: content` said, nothing tagged, and its pure step not named; a base the store holds; a failing step tagging nothing; a copy with `..` refused; a copy through the base's symlink to `/usr/lib` landing in the tree's, and one through its symlink to a host directory refused, nothing written there; and nothing left in `tmp/`.
  - **Sabotage,** baseline first, in scratch copies: the inputs, the step and the parent each left out of the key, every step networked, no refresh period, `/tmp` kept, a discard kept, copies resolved on the host, a copied directory's mode unset, a failing step tagged, no provenance, and the scratch left each failed a named case; the parent and the step's own line had no case to fail until one was written for them.

### 3.7 Directory sources — the primary mode

`(source "dir:./rootfs")` runs a plain directory as the machine's root. This is Hull's default way of working, not an escape hatch: the store, manifests, and pulls are bypassed entirely; the directory *is* the machine's filesystem, on every backend, with no conversion step: ns idmap-bind-mounts it as rootfs, and vm/emu export the same directory as the rootfs virtiofs share.

Write semantics are per machine:

- `(mutable direct)` (the default for dir sources): writes land in the directory itself. Edit a config file on the host, restart the service in the guest — or the reverse. `git status` your rootfs if you like; the files are the truth. (This describes `bind` and `passthrough` projections; a block projection cannot write through to the directory, so the matrix rejects `direct` there unless `writeback` is declared — §3.9.)
- `(mutable overlay)`: the directory stays pristine; writes go to the machine's `upper/` exactly as with image sources.

Ownership: a single-uid tree — the common case for a service rootfs — needs nothing special: the user's files are root's in a machine, on chroot by its user namespace and on vm and emu by qemu's (§4.11). **A tree of many owners keeps them in the store's manifest, given back when a machine starts, as §7 decided 2026-10-22 and 2026-10-23,** not as a `user.hull.owner` xattr on each file, which this paragraph once said: an idmapped mount maps ranges and not a file's own attribute, so presenting such xattrs would need a FUSE layer of its own. The holder chose the manifest's way on 2026-10-23.

**Layers and a kept upper, designed 2026-10-23 at the holder's asking, built on chroot the same day:** a read-only template with more read-only layers over it, and the machine's writes kept in a directory of the user's that may hold files of its own, as unionfs did and overlayfs, its successor in the kernel, does.

```scheme
(machine
  (source "dir:./template")              ; the lowest layer, read-only
  (layers "dir:./site" "dir:./extra")    ; each above the last, read-only
  (mutable overlay)
  (upper "./data")                       ; writes, kept
  (command "/bin/sh"))
```

The upper is a key of its own, beside `(mutable overlay)`, where the design first had `(mutable (overlay (upper …)))`: that would have made `mutable` a record in every engine's reading of it, for no more than one key says.

- **chroot, built:** overlayfs in the machine's own namespaces, its lower layers the source and then each of `layers`, the last topmost, its upper `./data`, made if missing, which a user namespace may mount on 5.11 and later. A removal of what a lower layer has is a whiteout in `./data`, a 0:0 device node, and its directories carry `user.overlay.*` xattrs, both the user's to read and remove. overlayfs wants the upper and its work directory on one mount, so the directory holding both is cloned once; the work directory, `.data.hull-work` beside it, is hull's, and is made the user's own group and not setgid, since overlayfs refuses a work directory of a group the namespace does not map, `EPERM`, which is what one inherited from a shared setgid directory is; the upper itself it takes in any group. Each layer, and the upper, is cloned while its path is still the host's. **Measured** in `test/cli_test.sh`: a template beneath a layer, the layer's file winning, an upper with a file of its own, a write landing in the upper and a removal there as a whiteout, the template and the layer untouched, and a second run seeing what the first left; an upper inside a directory setgid to another of the user's groups working; layers without an overlay refused. **Sabotage:** baseline first, in scratch copies: layers ignored, their order reversed so the template won, the upper left in memory, the work directory left in its inherited group, and layers allowed without an overlay, each failed a named case.
- **vm and emu, built the same day:** the guest's overlayfs cannot take a 9p share as its upper, so the overlay is mounted host-side: qemu's child unshares a mount namespace beside the user namespace it already runs in, stages the source, each layer and the upper's directory in the machine's runtime directory by `open_tree` clones, mounts the overlay at `merged` there, a tmpfs being the upper where none is kept, and qemu shares `merged`, writable, which the agent then mounts as a directory in place rather than laying its own overlay. The work directory is made as on chroot. The staging directories are empty on the host, their mounts having been in qemu's namespace, and the engine removes them by name with the machine's directory. **Measured** in `test/qemu_test.sh`: the chroot case on a vm, the layer winning, the write and the whiteout in the upper and the template untouched, and a second vm seeing the first's; the first run left two machine directories, the staging not yet removed, which the suite's last case caught. **Sabotage:** qemu sharing the source rather than `merged`, the agent laying its overlay anyway, and the staging directories left unremoved were each caught, the second by the template being written and the third by the leftover-directory check.
- **docker:** refused, its writable layer being the daemon's.

**Layered volumes, asked for by the holder 2026-10-23 and built the same day:** the stack above, at any path in the machine, as many as are needed, each with its own layers and its own upper or none, so that a machine is assembled from plain directories and nothing is ever rolled into an image file to give it a writable or layered part. The root's `(layers …)` and `(upper …)` are the same thing for `/`.

```scheme
(machine
  (source "dir:./rootfs")
  (mutable overlay)
  (volumes
    (volume (guest "/etc")                 ; a template, a site layer, edits kept
            (layers "dir:./etc-template" "dir:./etc-site")
            (upper "./etc-data"))
    (volume (guest "/var/lib/app")         ; a seed, its writes in memory
            (layers "dir:./seed"))
    (volume (guest "/usr/share/docs")      ; two read-only layers, merged
            (layers "dir:./docs" "dir:./docs-local")
            (mode ro))
    (volume (host "./srv") (guest "/srv"))))
```

A volume is a `host` directory or a stack of `layers`, never both; `upper` needs `layers`, and a volume of `(mode ro)` keeps no writes, so it takes none; each is refused by the spec, naming the key. A read-only stack of two or more layers is an overlay with no upper; one of a single layer is that layer bound read-only, since overlayfs refuses a single lower layer with no upper. A guest path that is not in the machine is made where the root is an overlay, whose upper takes it, and refused in a directory used in place or under a read-only root, where it would be made in the user's own tree, naming it as the guest path, which raidcfgd's message of 2026-10-22 asked for, as Docker makes a mount point. `engine/stack.c` stages one stack for both engines, by `open_tree` clones of each layer and of the upper's directory, in a directory of its own: `lower0`, `lower1`, … and `kept` or `mem`, its tmpfs, and `merged`; its work directory is made as the root's. overlayfs leaves a `work` directory in the work directory, mode 000, which the user could not then remove: the engine gives it back, 0700, when the machine is destroyed, overlayfs making it again on each mount. Measured beforehand in a probe: an overlay mounted by `fsopen` in a user namespace refuses, `EINVAL`, an upper on a detached mount and lower layers that are detached clones, so the stack is staged on attached mounts rather than built from descriptors.
- **chroot:** each stack is staged in the machine's runtime directory, made for it, under a tmpfs mounted there in the machine's own namespace, so that on the host it stays empty; staged before the root's overlay, while the host's paths are still to be seen, and moved to its guest path after `pivot_root`, as a plain volume is. Many uids are not mapped where a volume's upper is kept, as where the root's is, since an owner other than the user would then be one on the user's disk. **Measured** in `test/cli_test.sh`, on a root used in place: a stack at `/mnt` of the template and the site above, the site winning, the upper's own file read, a write landing in the upper alone and nowhere else, the removal seen by a later run; with no upper, a write made and found on no disk; read-only of two layers and of one, read and refused a write; the kept upper's work directory left enterable; no machine directory left; and a volume's missing guest path refused in place and made above an overlay, the dir keeping no trace.
- **vm and emu:** each stack is staged in `v0`, `v1`, … of the machine's directory, in the mount namespace qemu's child unshares for the root's overlay, and qemu shares its `merged` as the volume, read-only where its mode is; the agent mounts it as any volume, making a missing guest path where the root can be written. The staging is removed by name with the machine's directory. **Measured** in `test/qemu_test.sh`: the same stack at `/stk`, kept, in memory and read-only, as on chroot, and the kept upper's work directory left enterable.
- **docker, since 2026-10-31:** no overlay is mounted -- the daemon would mount it as root, leaving its work directory root's on the user's disk -- but each stack is laid into the machine's dir import as layers of its own above the root's, each written beneath its guest path, `engine/tree.c`'s `hull_tree_tar_under`, the directories above it given the topmost root tree's metadata for them; its lowest carries docker's opaque marker, so what the root has at the guest path is hidden as a mount hides it. A kept stack's upper is the stack's top layer and is given back what the container changed beneath the guest path as the root's upper is (§3.7's `upper`), the root's upper never taking it; a stack with no upper writes into the container and nowhere on disk; a read-only one is its guest path in docker's `ReadonlyPaths`, which replaces docker's own list, so `/proc/bus`, `/proc/fs`, `/proc/irq`, `/proc/sys` and `/proc/sysrq-trigger` are given beside it, measured read-only still. An export leaves the guest path empty, as chroot's leaves a mount point. An image ref is refused it, its layers being the daemon's. **Measured** in `test/docker_test.sh`: a stack of the template and the site at `/mnt` over a root with its own `/mnt/under`, the site winning, the upper's file read, `under` gone, a write and a removal landing in the upper alone, a stack in memory writing nowhere on disk, a read-only one refusing a write, and an export holding `mnt/`, `ro/` and `var/seed/` empty; **sabotage,** the stacks left out of the import, failing both cases. **A mount point inside a bound volume, on docker, since 2026-11-01:** docker makes a missing mount point as root, so a volume whose guest path lies in another volume bound from the user's directory, or the secrets' `/run/hull/secrets` in one, and is not there, left a root-owned directory on the user's disk -- measured, a volume at `/mnt/x` over one at `/mnt` from `./a` left `./a/x` root's. It is refused now, naming the mount point and the volume; one that is there runs. Found by the lens of `(mutable direct)`'s mount points (`frame_direct`). **Measured** in `test/docker_test.sh`, both, nothing made where refused; **sabotage,** the check left out, failing both.
- **Sabotage:** baseline first, in scratch copies, its qemu suite passing whole: on chroot, the volume bound from its first layer rather than its stack, the guest path never made, the work directory left at 000, `host` allowed beside `layers`, `volumes.layers` never asked, and the layers in reverse order; on a vm, qemu sharing the first layer rather than `merged`, and the staging left unremoved. Each failed a named case.

**Image volumes, `(volume (block "disk.img") (guest "/mnt") (mode ro))`, since 2026-11-02, agreed with the holder the day before:** a file holding one filesystem, mounted at the guest path, read and written in place, or read-only. `block` stands alone, never beside `host` or `layers`, and takes no `upper`; the spec refuses each, naming the key. The matrix asks `volumes.block` once, as it asks `volumes.layers`.
- **Why the vm and no other engine, and why rootless:** mounting a filesystem image is a host kernel's act, which an unprivileged user namespace may not do for ext4, xfs or btrfs; a guest's kernel is its own, so qemu attaches the file the user owns as a virtio disk and the agent, the guest's root, mounts it. So it is native on vm and emu with no root mode. chroot refuses it, naming `--backend vm`, rather than offering a root token: the rule in §7 is that root is offered only where no rootless engine can do the thing (`hull_registry_rootless`), and one can. docker refuses it, mounting no image file into a container.
- **How:** `engine/access.c`'s `hull_access_filesystem` reads the image's superblock -- ext2, 3 or 4, xfs, btrfs, vfat, iso9660, squashfs, erofs. The engine reads it on the host and refuses one it does not know, a disk of partitions among them, before any machine is made, naming the types; it puts `virtio_blk` and that filesystem's module in the initramfs, attaches `-drive file=…,format=raw,if=none,id=vN` (`readonly=on` for `(mode ro)`) and `-device virtio-blk-pci,serial=vN`, the tag a 9p share would have had. The agent finds the disk whose `/sys/block/vd*/serial` is the tag, waiting two seconds for it to probe, reads the same superblock there and mounts it as that type, read-only where the mode is -- by the type rather than trying each, since with two images two filesystems are loaded and the wrong one's refusal would be the one said. qemu locks the image, so a second machine cannot open it while one has it. A kernel of `(kernel "path:…")` whose modules the host lacks is taken to have its drivers built in, as for every other device.
- **A soft dependency, found by the first boot:** ext4's mount failed `ENOENT`, which is the crypto API finding no `crc32c`. `modules.softdep` has `ext4 pre: crypto-crc32c` (and `jbd2`, `btrfs`, `libcrc32c` the same), which modprobe resolves through an alias, and the guest has no modprobe: so `find_modules` takes a name led by `?` as a soft dependency, loaded where the host has it as a module and passed over where it is built in or absent, and ext4, xfs, btrfs and erofs ask `?crc32c_generic`, before the filesystem, since `libcrc32c` allocates it as it loads.
- **Measured** in `test/qemu_test.sh`: an ext4 image made by `mke2fs -d` as the user, read in the guest and written there, the write seen on the host by `debugfs`; read-only, refused a write, `Read-only file system`; an image of zeroes refused, 125, before boot. **Sabotage,** each in a scratch copy, failing its case: the agent not unmounting at power-off (the image left needing recovery), the soft dependency not loaded (every mount `ENOENT`), and an unknown image not refused on the host.
- **One uid, with an upper on disk:** an owner other than the user written there would be a subordinate id's file on the user's disk, which §7's decision rules out, so such a machine is mapped as one uid.

Images and directories are interconvertible: `hull commit` on a dir-source machine produces a manifest, and `hull materialize <ref> ./dir` unpacks any image — including any pulled Docker Hub image — into a directory you can then run directly, edit, and re-commit. Directories are the working currency; manifests are optional packaging for shipping, signing, snapshots, and dedup.

### 3.8 Deployment & CI without images

The dominant pipeline today is: build → `docker build` (re-tar the artifacts you just built) → push to a registry → pull on the target → unpack → run. Hull's equivalent deletes the middle entirely:

```sh
# CI job
make build DESTDIR=out/rootfs                       # or unpack any release tarball
rsync -a --delete out/rootfs/ deploy@host:/srv/app/rootfs/
ssh deploy@host hull restart app                    # hull.conf: (source "dir:/srv/app/rootfs")
```

- **The deployable unit is a directory.** Transport is anything that moves files; rsync's delta transfer is strictly better granularity than image layers, and `hull check` in CI guarantees the tree runs on every backend you care about — without a registry, auth tokens, image GC policy, or tag-mutation surprises anywhere in the pipeline.
- **Rollback is a directory too:** keep N previous trees and point the spec (or a symlink) back at one. Instant, and you can diff the two trees with standard tools to see exactly what a rollback changes.
- **Versioning lives where it already lives** — your VCS and CI artifact storage — instead of in a second content-addressed system with its own lifecycle.
- **Staging equals production mechanics:** the same rsync'd tree runs under `ns` on a laptop, `vm` on the server, `emu` in a cross-arch CI matrix. The files never change shape.

When a team later wants dedup across many machines, signed snapshots, or to publish to an OCI registry, the optional store (§§3.1–3.6) bolts on without changing this workflow — `hull commit` bridges a directory into it at any time.

### 3.9 Projections — when a real image is genuinely needed

Hull's model admits an honest tension: composefs is a binary metadata blob over files stored elsewhere, and virtiofs is a filesystem-shaped protocol over host files — both *simulate* a filesystem while the truth lives in a directory. Some consumers need the real thing. The reconciliation is to make how a tree is **presented** a first-class, explicit concept, governed by one principle:

> **The files are the single source of truth. Everything image-shaped is a derived projection: content-addressed, cached, regenerable, never authored directly, and never allowed to diverge silently.**

One tree, three projections:

- **`bind`** (ns) — the files themselves, via idmapped bind mount. Nothing simulated.
- **`passthrough`** (vm/emu) — virtiofs; a protocol in the middle, but still the same live files. Metadata blobs used here (the composefs image in `mounts/`) are disposable caches, regenerable from the manifest or tree at any time — they never hold state of their own, and `hull verify` regenerates and compares if one is ever in doubt.
- **`block`** — a real filesystem image, actually built (deterministic mkfs from the tree, systemd-repart-style), for consumers that legitimately need one: the virtualbox/vmware/hyperv engines (no virtiofs), `full`-profile boots wanting a partition table and bootloader, and workloads needing block-level fidelity — swap, O_DIRECT, loop mounts inside the guest, filesystem-specific ioctls, mandatory locking.

Rules that keep block projections honest:

1. **Derived, never authoritative.** A block image is keyed by the content hash of its source tree/manifest; identical tree ⇒ identical image bytes (reproducible mkfs), so caching is sound and `hull verify` can prove a cached image still matches. Deleting every projection loses nothing.
2. **The write path must be explicit.** Under a block projection, guest writes land in a qcow2 overlay — not in your directory. Therefore `(mutable direct)` + block projection is **rejected** by the matrix (your files would silently go stale) unless you opt into `(writeback sync-on-stop)`, which syncs the overlay back to the directory on clean shutdown and documents its crash window. There is no configuration in which the directory and the image can quietly disagree about which one is real.
3. **Need is declared, not discovered.** `(projection auto)` (default) lets the plan step choose per engine; a spec that needs passthrough-hostile semantics declares them — `(fidelity inotify flock odirect)` — and the plan either selects a projection satisfying every declared need or rejects with the reason. Fidelity gaps become matrix rows, found at plan time instead of by 2 a.m. breakage.
**Built 2026-11-02 on qemu, the first engine to declare `projection.block`:** the root an ext4 image of the directory, `root.img` in the machine's directory, built by `mke2fs -d` as the user as the machine starts -- no mount, the tree read as files -- and attached as a virtio disk with the serial the root share's tag would have had, which the agent mounts as an image volume's (§3.7); the machine's writes are the image's and go with it, so it runs under `(mutable overlay)`, and rule 2 above keeps `(mutable direct)` out. Its UUID, hash seed and creation time are fixed and mke2fs takes the tree in sorted order, so one tree gives one image's bytes, rule 1, measured on two copies of a tree made in opposite orders; it is built afresh each run, not yet cached by the tree's hash. Sized as the tree and a quarter again, and 256 MiB for writes, sparse. A filesystem made by mke2fs has its `lost+found`, which the machine sees. **Its owners, since 2026-11-12:** mke2fs is given a tar of the tree as the machine sees it rather than the directory, written by `engine/tree.c`'s `hull_tree_tar_rooted`, the user's files root's, uid and group, as a store's commit takes them and a shared tree shows them; and a stored image's `(owners …)` go into that tar, which mke2fs takes since e2fsprogs 1.47.1, setuid bits and all, with no subordinate range of the host's needed. Before, `mke2fs -d` of the directory kept the disk's owners, so the guest saw its root's files as the host user's uid, here `users`' group too, and a stored image could not have a block root at all, owners being refused beside it and the frontend choosing composefs for it: netcfgd's `(sleep true)` machine of a stored image met both (cc-inbox 2026-11-11). The frontend now takes the checkout under `(projection block)`. The tar is a file beside the image, gone once it is built, since mke2fs reads a FIFO as a directory; the tree is held twice for that while. Layers, an upper and an export, a host-side overlay's, are refused beside it. **Measured** in `test/qemu_test.sh`: the guest's `/` is `/dev/vda`, ext4, read-write, a write there made and not in the directory, and the probe root's; an owners list's 101:102 in the guest and not on the user's disk; `(mutable direct)` under it refused at plan. The probe was 0:100 in the guest, this tree's group, until the group was mapped with the uid. **Sabotage,** the agent ignoring the projection, the machine not starting. Not yet: the cache, and any other engine.

**`(writeback sync-on-stop)`, built 2026-11-12 on qemu,** rule 2's way to write a directory in place under a block projection: `(projection block) (mutable direct) (writeback sync-on-stop)`. Once the guest has powered off clean -- its workload ended, `hull stop` included -- and before the machine's end is said, the image's tree is made the directory's: the agent syncs before it powers off but does not unmount, so `e2fsck -E journal_only` replays the image's journal and nothing else, then e2fsprogs' `debugfs` (the package `mke2fs` already comes from) dumps the tree as the user, and `engine/writeback.c` mirrors it over the directory by descriptor, never following a symlink: a file, directory or symlink written where it differs, with its mode and times, a file renamed into place so a reader sees old bytes or new, and one the image lacks removed. A file whose bytes and mode match is not touched, so one changed file is one file rewritten. **What it does not carry, declared as `writeback.sync-on-stop: emulated`:** owners other than the user's, a user being able to give no other; device nodes, FIFOs and sockets, which `debugfs` does not dump and which are left in the directory as they were rather than removed; hard links, which come back as copies. A top-level `lost+found`, which `mke2fs` makes, is not made where the directory had none, and the agent makes nothing in such a root unasked (`/etc/hosts`, a modules directory), as in a directory used in place, where it would otherwise treat the image as scratch. **The crash window rule 2 names:** a machine killed, or one that never powered off clean, is not written back, and says so on its stderr; hull ending part-way through leaves the directory part written. A failure says why on the workload's stderr and ends the run 125. **Rejected:** mounting the image, which needs root; asking the agent for a tar of its tree before it powers off, which would read a live filesystem while the workload's last writes might still be landing; a sync on every write, which is no longer a block projection. **Measured** in `test/qemu_test.sh`: a run stamping a file, making a directory and a file in it, and removing a file and a directory, each reaching the directory; a file it did not touch keeping its inode, a FIFO kept, no `lost+found` or `/etc` made; and the key without a block projection refused at start.

4. **Self-containment is an export, not a mode.** When a machine must leave Hull — boot under plain QEMU, ship to a cloud, run under VirtualBox on someone else's laptop — `hull export --bootable <machine> disk.img` emits a standalone image (partition table, bootloader, kernel, tree) as a deliberate border artifact, exactly like OCI push: a copy that leaves the truth behind, and says so. **Built 2026-11-03 for UEFI, §3.13.**

### 3.10 Media sources — file collections for what we used to store as images

The motivating case: DOS-era games installed from CD-ROM, frequently with copy protection that reads deliberately damaged sectors, subchannel data, or a nonstandard TOC. Until now the only faithful container was a *more* powerful image format — BIN/CUE, raw dumps — an opaque blob precisely because a filesystem can't express those quirks. Hull generalizes §3.9 from filesystems to **media**: store the disc as a collection of plain files, where the structure a filesystem can't hold — and the quirks and unstructured binary data — are *also* files.

```
game/
  hull.conf                 # (backend dosbox)
  c/                        # the installed game: plain files, the DOS C: drive
  cd/
    files/                  # the disc's ISO9660 tree, plain files
    media.conf              # TOC: track layout, modes, pregaps, volume id, timestamps
    tracks/02-audio.wav     # audio tracks as ordinary audio files
    quirks/
      subchannel.bin        # subchannel stream (the copy-protection carrier)
      bad-sectors.conf      # addresses expected to error, and how
      sectors/0x1A40.raw    # raw overrides where mastered bytes ≠ file bytes
```

```scheme
(machine
  (source "dir:./c")            ; the saves (below)
  (media
    (medium
      (type cdrom)
      (source "dir:./cd"))))    ; or "tar:./cd.tar"
```

- **Projection does the reconciling.** The engine needs a disc, so Hull compiles the collection into a bit-faithful virtual disc on demand — derived, content-keyed, disposable; §3.9's rules apply unchanged. Copy-protection checks pass because bad sectors, subchannel data, and the TOC are replayed from the quirk files at the right addresses. And read-only media has no write-path problem at all — the game's *saves* go to `c/`, which is an ordinary dir source with `direct` writes.
- **Quirks are formally a patch.** The definition is exact: `naive = project(files, media.conf)` is deterministic; `quirks = delta(original, naive)`, computed at import and stored as addressed byte/sector patches; reconstruction is `naive + quirks`, verified against the recorded hash of the original dump. Three consequences. *Import is automatic:* `hull media import disc.bin` extracts the files, projects naively, diffs at sector level — whatever fails to round-trip **is** the quirk set; nobody authors quirk files by hand. *Losslessness is provable:* `hull media verify` reconstructs and compares hashes, so converting an image to a file collection is demonstrably exact, not hopefully exact. *Projector versions are frozen:* a patch is only stable against a stable base, so projection algorithms are versioned and immutable once shipped — `media.conf` names the projector version its quirks patch against, new versions ship alongside old ones (like compression formats), and `hull media rebase` re-derives the quirk set against a newer projector as an explicit, hash-verified operation.
- **Built 2026-11-04 for a disc image: `hull media import IMAGE DIR`, `hull media verify DIR`, `hull media export DIR IMAGE`,** and `hull import IMAGE DIR`, the same (`engine/media.c`). The tree of the primary volume descriptor becomes `files/`; `layout.conf`, a line each, says at which sector each file's bytes sit; the projection is those files placed at their sectors over nothing, the disc's own layout, not `hull_iso_write`'s, since a file moved by one sector would make every sector after it differ and the patch the whole disc; and `quirks/sectors/0xS.raw` is every run of bytes that differs, found by the diff: the descriptors, the path tables, the directories, a boot area, whatever no plain name could be given. **The result is reassembled by the function a machine's disc is made with and its sha256 held to the original's before the import is called done,** and since format 2 its digest by the MiB as well (`regions.conf`, §3.13's taking), so a file changed, or grown past its size, is a `verify` that fails. What is read is somebody else's disc: every extent is checked against the image, a name that is not plain is not a path, a directory is walked once, and nothing about the image can make the result inexact, only larger: a record that lies is left to the diff. An image with no volume descriptor is the ladder's last rung, one run from sector 0. A collection of this shape runs as it is: DOSBox mounts the disc reassembled, `quirks/sectors` being bytes of the disc; a `quirks/` holding anything else, or one in a collection `hull media import` did not make, stays refused, and dosemu2, which redirects the files alone, refuses the collection rather than give a layout-dependent program the wrong one. **Measured** in `test/media_test.sh`, in `make test`, on an image from `test/iso.py`, which shares no code with hull: exported byte for byte; a file edited and a file grown failing `verify` and passing again put back; `../media.conf` in a layout refused; a blob exact and all patch; a disc whose record names `../../ESCAPE` at an extent past its end coming back as it was, nothing outside the collection. And in `test/cli_test.sh`, DOSBox `TYPE`ing the file from such a disc. 300 randomly damaged images under ASan and UBSan each reassembled exact, by hand. Three bugs in the first draft found by these: an empty file list given to `qsort`, a grown file passing, its tail never read, and a volume label of `(bytes ` read as that field of `media.conf`, in `make check-fuzz`'s first seconds, whose third target this is: each input a disc from sector 16 on, the run stopped where an import fails to reassemble or anything is made beside the collection. **On real discs, 2026-11-04, each exported again identical by `cmp`:** VirtualBox's `VBoxGuestAdditions.iso`, 61.5 MB, 45 files, a patch of 36,864 bytes (0.06%); a Windows-era game disc, 472.8 MB, 799 files, 83,968 (0.02%); and a Devuan netinstall, hybrid and bootable, 324 MB, 1,046 files, 2,027,520 (0.6%, its boot area and what no directory names); 15 s the largest. **A raw dump, `hull media import X.cue DIR`, the same day:** the sheet's one `.bin`, a Mode 1 track and audio after it, is taken apart: the data track's 2048 bytes a sector imported as the disc above, each audio track `tracks/NN.wav`, its samples the dump's, the sheet kept as it came. **A data sector's other 304 bytes follow from its data and address**, sync, header, EDC and the P and Q parity of ECMA-130's annex A, so they are regenerated, and `quirks/raw/0xS.raw` is every run of bytes that regenerating does not give: which is where a protection's bad EDC lands, by the diff, nobody naming it. A disc with none has no `quirks/raw`, and a machine reads it as it reads any collection, DOSBox playing its tracks from the same `tracks/`; with one, it stays refused, since no emulator here reads a disc raw and a check of it would fail. `verify` and `export` take the dump's own hash. **Measured** with `test/raw_disc.py`, which makes sectors by ECMA-130's own statement, the EDC by polynomial division a bit at a time and each parity pair by solving the annex's two check equations over GF(2^8), where hull uses the usual table recurrence: no `quirks/raw`, so the two agree on every byte of every sector; a sector with its EDC flipped being the quirk, `0x12.raw`, and no other; the dump exported identical; a changed audio sample failing `verify`; and DOSBox's MSCDEX reporting the track, in `test/cli_test.sh`. No real dump was to hand to run it on. **A sheet of several files, a track each as a Redump set has them,** is one dump of them end to end, `(parts (part NAME BYTES) ...)` in `media.conf`, and `export` gives each back with the sheet in the directory it is told. **A disk of FAT 12, 16 or 32 the same day,** a floppy or a volume with no table: its boot sector's parameters each checked, cluster chains walked with a bound, a chain that loops, ends early or leaves the disk being no file and so the diff's; a file whose clusters are apart a layout line a run, `SECTOR SIZE @OFFSET/TOTAL PATH`, the layout's sector the disk's, `(unit 512)`. Long names stay in the patch, the short name being what DOS software asks for. **And a floppy is media now:** `(medium (type floppy) (source "dir:./fd"))` or an `image:`, at A: then B:, on DOSBox by `imgmount -t floppy`; dosemu2, mounting no image, refuses it. **Measured** on a 1.44 MB floppy from mtools, which shares no code with hull, a delete leaving a file in two runs: its bytes in a file, the image exported identical, a patch of 5,632 bytes (0.4%), a FAT entry made to loop leaving an image exact all the same; and DOSBox `TYPE`ing a file from it both ways. **A partitioned disk, the same day,** by GPT or MBR: each FAT partition's tree under `files/pN`, N its place in the table, and the table, the gaps and every partition of another filesystem the patch's. **And ext2, ext3 and ext4,** on a disk or in a partition: a file's blocks found by its extents or indirect blocks, every block number checked, each run a piece, a hole a place no piece covers. A file keeps its mode and a symbolic link is one, so that the tree runs: a Linux disk's `files/` is a machine's `dir:` source, measured by running the probe on chroot from such an import. A device has no bytes of its own, and every owner has no place in a tree the user owns: both stay in the patch. **An ext disk's owners are recorded since 2026-11-12, for `(owners PATH)`:** `owners` beside `files/` for a disk that is one filesystem, `owners.pN` for partition N, each line of hull_give_owners's form (UID, GID and the tree's own path, each NUL-ended), a file root owns needing none, since the user's tree is what a machine sees as root's. So `(source "dir:./disk/files") (mutable overlay) (owners "./disk/owners")` runs a Linux disk with its owners back, where many uids are mapped. The list is no part of the disk: `verify` and `export` are as before. **Measured** in `test/media_test.sh`: an ext4 image made from a tar with a file and a link at 101:102 and a directory at 0:5, those three listed and nothing else, the disk still exact, and on chroot the probe reading 101:102 and 0:5 back. A build directory setgid to a group the machine does not map refuses every owner, which the case avoids by giving the import's tree the user's own group. **Sabotage,** nothing recorded, three cases failing. A device node is still the patch's alone. Measured on an MBR disk from mtools, a `hull export` image, GPT with its ESP, and `mke2fs -d` images of each kind, ext2 at 1 KiB blocks reaching double indirection and a file with a hole: each tree the tree by `diff -r`, each image exported identical, a 16 MiB ext4 image's patch 109,056 bytes. **A virtual machine's disk the same day:** qcow2, VMDK, VDI, VHD and VHDX, known by their magic, converted to raw by `qemu-img` and taken apart as a disk. What is exact is the raw disk, which `verify` and `export` give, the container's own bytes being no part of it: its allocation and metadata are not kept, so a qcow2 does not come back a qcow2, and §3.13's "bit-exact when the projector permits" is not met for these. **Sparse images:** a 128 GiB disk holding 100 MB took over half an hour, a SHA-256 reading every zero three times, and 8 s now: the diff passes over what is a hole in both, and an image mostly holes is digested over its non-zero blocks, each with its offset, `(sparse true)` in `media.conf` saying that it is no plain sha256. A setuid bit is set last, a write clearing it. **A disc's Rock Ridge owners, since 2026-11-12:** a record's `PX` entry (IEEE P1282), in its System Use area after the padded name, gives its uid and gid, listed in `owners` beside `files/` as an ext disk's are (§3.10's ext import), for `(owners PATH)`; a disc with no Rock Ridge has none, and the names stay the volume's plain ones. **Measured** in `test/media_test.sh`, `test/iso.py` given a `PX` entry: the owner listed, a plain disc listing none, and the disc exported back byte for byte; **sabotage,** `PX` never read: the case fails. **An ext disk's devices, FIFOs and sockets as text, since the same day:** a tree the user owns cannot hold them, so they were in the patch alone; now each is a line of `devices` (or `devices.pN`) beside `files/` -- its kind `c`, `b`, `p` or `s`, its `major:minor` as the inode's `i_block` gives it, old form or new, its mode in octal, its path -- for a person to read; the patch still carries them, so the disk comes back the same. **Measured** in `test/media_test.sh`, the ext disk given a character device and a FIFO; **sabotage,** none listed: the case fails. **Not yet:** a machine given them, which a user namespace cannot make, a vm's guest root could (FAT has no owners); Mode 2 and subchannel; the containers themselves; Joliet and Rock Ridge names, the volume's plain names being what `files/` shows; a partitioned disk or a filesystem image, which §3.11 wants by the same algorithm with a projector each.
- **Graceful degradation ladder.** Best case, everything is meaningful files. Middle case, files plus small binary quirk sidecars. Worst case — a protection scheme that defeats reconstruction — one honest `raw.bin` blob *as a file inside the collection*. The worst case equals today's status quo; the typical case is a diffable, greppable, dedup-friendly directory where the game's files are just files.
- **`tar:` sources.** Any dir-shaped source can be a tarball (`(source "tar:./game.tar")`), transparently unpacked to a content-keyed cache — a transport convenience, not another format. **Built 2026-11-02 for machine sources:** the tarball, relative to the file, is committed to the store as `tar/` and the first 32 hex digits of its bytes' sha256, its owners kept as `hull commit --tar` keeps them and its arch the machine's or the host's, and the machine runs as on the stored tree it then is -- the store's checkout under `(mutable overlay)` -- on every engine that runs one. It is committed on its first plan or run, the same bytes again being the same ref, and `hull gc` takes it with any other ref only once untagged. Before, every engine refused it at plan. **Found on the way, the store's tar reader:** a tree tarred as `tar -C DIR -cf X .` names everything from `./` and the root itself `./`, which the store kept, so the checkout refused the manifest; the leading `./` is taken off and the root left out. POSIX ustar's prefix, a long name split at a slash, was ignored, and GNU's own long names and link targets, its default past 100 bytes, were left out with a warning: both are read now, the prefix only under POSIX's magic, GNU's header keeping times there. **Measured** in `test/store_test.sh`, a tar of each writer's naming committed and read back, `./` gone and the root no entry, a 131-byte path whole by ustar and by GNU, and a GNU long link's target; in `test/cli_test.sh`, a machine from a tarball of the test's rootfs made with `tar -C … -cf … .`, run, its ref `tar/…` in `hull images`. **A medium's `tar:` or `pack:` collection, since 2026-11-05:** committed to the store as a machine's is and given to the engine as the `dir:` of its checkout, so every engine that takes a collection takes one, a disc travelling as one file. **A ustar header is not yet a situ description,** situ's word of 2026-11-03 on what hull sent it as section 19: `octal` is a radix since its `26.756`, but a ustar number field ends at a NUL or space before its width, and whether a fixed-width text number may stop short is a language decision of situ's holder, recorded in situ's open register with its measurements. So the readers here stay hand-written, held by the cases above; this is a format situ cannot yet describe, not a fault in either.
- **The pattern generalizes.** Floppies (files + boot sector + interleave quirks), cartridge dumps (blob + header metadata as files), and media nobody has thought of yet: sidecar schemas are per media type and versioned, and each engine declares which media types it accepts in its capability table — a dosbox engine accepts `cdrom` and `floppy`; a vm engine accepts `cdrom` (as an emulated drive) and `disk`. §3.11 states the generalization in full.

### 3.11 The universal decomposition — structure + patch

§3.9 and §3.10 are two instances of one law, and the law is Hull's actual foundation:

> **Every opaque binary artifact is stored as `project(structured files) + patch`, where the projector is deterministic and version-frozen, the patch is the recorded delta to the original, and `hash(project(structure) + patch) == hash(original)` is checkable at any time.**

| Artifact | Structure (plain files) | Projector | Patch typically covers |
|---|---|---|---|
| Container image (OCI) | file tree + manifest | layer serializer | layer boundaries + compression quirks (only when digest-exact round-trip is wanted, §3.5) |
| Filesystem image | file tree + fs metadata (type, UUID, label, flags) | deterministic mkfs | bootloader gaps, hidden/unallocated residue, layout the rebuild doesn't reproduce |
| Partitioned disk (appliance firmware, SD-card image) | per-partition trees + partition-table file | repart-style builder | MBR gap bytes, vendor blobs between partitions |
| CD-ROM | ISO tree + TOC + audio track files | ISO/cue builder | subchannel data, bad sectors, raw sector overrides |
| Floppy / cartridge | files (or blob) + metadata | per-format builder | interleave, headers, undecoded regions |

What the generalization buys:

- **One import algorithm for everything.** `hull import <artifact>` is always the same shape: identify format → extract structure → project deterministically → diff against the original → store structure + patch. The reverse — reassembly — *is* the projector. New formats are new projector plugins, not new architectures.
- **The patch size is a measurement of understanding.** A perfect projector yields an empty patch; an unknown format yields patch = whole artifact (the honest blob, no worse than the status quo). Everything between is quantified opacity. Projector improvements shrink patches monotonically via `rebase`, and can never lose data — every rebase is hash-verified against the reconstructed original.
- **Dedup and transport come free.** Structure dedupes in the CAS like all other files; patches are usually tiny; rsync moves both efficiently. A thousand appliance images that share a base OS share it file-by-file, which no image-granularity store can do.
- **Everything is files all the way down.** Greppable, diffable, `git`-able, auditable with standard tools — the project's first goal, now holding even for artifacts that were designed to be opaque.

Invariants, restated once: projectors are deterministic; projector versions are immutable once shipped and named by the collections that depend on them; every decomposition is round-trip verified at import and re-verifiable forever; and patches are themselves ordinary addressed files — opacity is contained, never structural.

### 3.12 Projectors as descriptions — the situ layer

Projectors are not primarily code. A related project, **situ**, describes arbitrary protocols, file formats, and memory structures exhaustively in a description file, and generates accessor code (and more) from the description. Hull adopts it as the substrate of §3.11:

- **A projector = a situ description + an optional policy module.** The situ spec supplies the parser (import/decompose), the serializer (reassemble), and the very definition of "structure" for a format. Purely declarative formats — partition tables, cue/TOC layouts, headers, cartridge formats — need *no* procedural code at all: a new projector is a new situ file. Only formats with genuine policy (ext4's block allocation in mkfs, ISO9660 sector layout choices) add a small deterministic policy module alongside.
- **The closure:** the patch is, by construction, *exactly what the situ description does not yet describe*. Patch size across a corpus becomes a live completeness metric for the description; refining a situ spec measurably shrinks patches (via `rebase`, hash-verified, risk-free). "Quantified opacity" stops being a metaphor and becomes a number attached to a description file.
- **Projector versioning inherits from situ:** the frozen-version invariant maps to pinned situ description versions; a collection's `media.conf` names the description (and its hash) it was decomposed against.
- **Everything else that speaks bytes uses the same layer.** The agent control protocol (Appendix B), the manifest canonical encoding (Appendix A), and sidecar schemas can all be situ descriptions, with accessors generated for every component — C core, Qt GUI, TUI, guest agent — from one source of truth. One description language ends the codec-drift problem between components, and situ's ancillary generators (validators, pretty-printers, fuzzers) give `hull inspect <artifact>` and protocol fuzzing essentially for free.

**Decided 2026-10-09: Appendices A and B are situ descriptions.** The manifest is `manifest/manifest.situ` (A.2), the agent's messages are `agent/protocol.situ` (B.3) and their framing `agent/message.situ` (B.2), each held to its committed capability map by `make contract` and, for the first two, to bytes it must accept and refuse by `make test`. The appendices summarise the schemas and carry what a layout cannot state. Generator targets wait for the code that consumes them: so far only the framing generates C.

### 3.13 Representations — one identity, three forms

One identity (the manifest / tree hash), three representations, converted losslessly and hash-verified (§3.11 applied to hull's own formats).

**1. The in-fs format (the collection).** A versioned, situ-described layout: the payload as plain files, plus `.hull/` for what the filesystem cannot carry -- ownership records (mirroring `user.hull.owner` xattrs), media sidecars and quirks (§3.10), manifest fragments, the format version. Rule: **the payload must stay useful with `.hull/` deleted**. The working form: rsync it, `git` it, edit it.

**2. The `.hull` pack -- the single-file form** (`store/pack.c`, `store/pack.situ`).

| Property | What it means |
|---|---|
| Canonical | one tree, one pack's bytes under one libzstd (tar cannot promise this) |
| Layout | header, index upfront (seekable: one object read alone), manifest (A.1), each object once as its own zstd frame |
| Situ-described | `situc` reads and draws a pack apart from hull; the schema holds the digests strictly ascending and each frame inside the data (`frame_outside_data`); bounds 256 MiB manifest, 2^22 objects |

| Command | Does |
|---|---|
| `hull pack DIR\|REF FILE` | a directory committed first; a ref as it is |
| `hull unpack FILE\|- DIR` | into the store as `pack/` + the manifest hash's first 32 hex digits, every object and the manifest checked, then materialized |
| `hull inspect FILE` | the pack as text, nothing stored; a cut pack said, exit 1 |
| `hull pack --against BASE SRC FILE` | only objects BASE lacks; unpack takes the rest from the store, refusing (naming the base) where neither has it |
| `hull export --tar SRC FILE` | for someone without hull (the holder's word, 2026-11-09): a tar as (`hull_store_layer()`); zstd where FILE ends `.zst`/`.tzst`; `-` for stdout; a failure leaves no file |

- **Chunks within a file (Appendix C):** with `--against`, a file of 64 KiB or more whose path the base holds goes as a recipe against the base's object (content-defined chunks, gear hash, 8--128 KiB) where smaller; such a pack is version 2, so an older hull refuses it by version. Through a registry, object by object: Appendix C.
- **`(source "pack:./app.hull")`:** read into the store and run as the stored tree, as `tar:` is. **On chroot, served from the pack itself:** `engine/storefs.c` maps the pack and serves each file from its frame into a memfd, held to its digest (a changed byte is `EIO` on that file). Declared `source.pack.overlay`, emulated. Not so for a version-2 pack, a machine another engine may run, or a read-only root -- those are read into the store.
- **Tar stays an input** (`hull commit --tar`, `tar:`), being read everywhere; the pack is the form with an index, an identity and dedup.

**3. Foreign image files.**

- **Import** (§3.11's path): qcow2, VMDK, VHD/VHDX, VDI, raw, ISO/BIN-CUE, OVA/OVF (`hull media import X.ova`, its first disk taken), OCI tarballs (`hull load`, §3.5), Vagrant boxes -> a collection, re-exportable bit-exact where the projector permits. A VMDK beginning `# Disk DescriptorFile` is taken as VMDK.
- **Attach**, in place: `(source "image:./disk.vmdk")` on the pc class (§5.0). Trades inspectability for zero-cost onboarding.
- **A hypervisor's machine file read as the spec, since 2026-11-23** (asked by the holder): `hull run -f Old.vmx|Old.vbox` (`cli/vmconf.c`) and `-f Box.ovf|Box.ova` -- read as a pc-class `(machine …)`, as a `Vagrantfile` is (§9); `hull plan --resolved -f` prints it. Mapped: name, memory, cpus, firmware (UEFI, Secure Boot), vTPM (keys not carried, said), first NIC (e1000, e1000e, pcnet, virtio, vmxnet3; others an e1000, said), sound (`ac97|hda|sb16|es1370`), a USB pointer as `(pointer tablet)`, every disk/disc/floppy as `(media …)`, the boot device, IDE as `(machine pc)` else `q35`. Runs under the overlay unless the kept form says `(mutable direct)`.
  - **Refused, exit 2:** no disk; an image the registry lacks; a VirtualBox differencing image (naming `VBoxManage clonemedium`); in an appliance, an `href` absolute, a URL or through `..`, and an .ova member that is a link, device or fifo -- an appliance is a package handed on, so its images are its own files. `hull media import` and `hull vagrant box add` refuse a disk that is a link.
  - **An .ova** is unpacked once into `$XDG_CACHE_HOME/hull/ova/KEY`, its source recorded in `.hull-source`; `hull gc` removes one whose .ova is gone or changed. Only an appliance's first machine is read.
  - **Not yet:** the guest's display device (`std` VGA stands in). **A Windows guest's `STOP 0x7B` when its controller changes, since 2026-12-03, the holder's word that day ("fix the windows 0x7B with an explicit flag"):** `hull media boot-driver IMAGE ahci|ide [--discard-windows-state]` (`cli/bootdriver.c`), a command of its own so that nothing writes into someone's disk unasked. It sets the new controller's drivers to start at boot -- `storahci` (Windows 7's `msahci`) for q35's SATA, `intelide`, `pciide` and `atapi` for a pc machine's IDE -- and removes the `StartOverride` key Windows 8 and later keep beside them, in the SYSTEM hive's current control set, through libguestfs's appliance (rootless, `LIBGUESTFS_BACKEND=direct`) and `hivexregedit`; it reads the values back from the disk. Refused: a hive whose sequence numbers differ, its changes still in `SYSTEM.LOG1`/`LOG2` for Windows to replay over any edit (Fast Startup's shutdown leaves one so); a volume left hibernated or not cleanly unmounted, unless `--discard-windows-state`, which has ntfs-3g remove the hibernation file or reset the journal. The importers' note on an LSI, BusLogic or NVMe disk given as SATA names the command.
    - **Measured 2026-12-03** on the Windows 11 26H2 disk `hull setup windows` installed (on q35's SATA), under a qcow2 overlay: as it came, hibernated with a dirty hive, refused twice, nothing written; booted on hull's pc engine and shut down fully over its OpenSSH, its hive clean; `storahci` set to start on demand with a `StartOverride` of 3, as a Windows installed on LSI has it, the next boot gave no ssh in 15 minutes and wrote nothing to its System event log, and left the volume unclean -- refused without the flag; with it, `storahci` read back as starting at boot, and the next boot answered on ssh. virt-win-reg was not used: its inspection finds no operating system on a hibernated volume. `CriticalDeviceDatabase`, which Windows XP needed for a new controller, is not written: XP has no AHCI driver, and its IDE disks stay on IDE.

**The bootable export, principle 4's border artifact: `hull export --bootable SRC IMAGE [--init PATH]`** (`cli/export.c`), also `-f FILE [NAME] IMAGE` from a spec. A raw GPT disk that boots alone under UEFI, and under BIOS where `make limine` built Limine:

| Part | Holds | Made by |
|---|---|---|
| GPT | protective MBR, both headers and arrays | `cli/export.c` |
| `hull-esp`, FAT32 | Limine's `BOOTX64.EFI`, `limine.conf`, kernel, initramfs | `mkfs.vfat --invariant`, mtools |
| `hull-root-HEX8`, ext4 | the tree, owners kept | `mke2fs -d` reading `hull_store_layer()`'s tar |
| `hull-bios`, third | Limine's BIOS stage, else empty | `limine bios-install IMAGE 3` |

- **Rootless** (no loop mount) and **deterministic** (IDs from the manifest hash, fixed times): two exports are the same bytes.
- **Initramfs** is a vm's plus `/hull/boot`: the agent mounts the partition by `PARTNAME` and execs the init, then the kernel's order; with none, powers off.
- **Kernel:** the host's `/boot/vmlinuz-RELEASE`, for virtio, SATA, IDE and NVMe disks; where unreadable, the fetched Debian kernel (Appendix F), never hull's own (real disks need AHCI/NVMe). `HULL_BOOT_DIR` names another `/boot`.
- **Limine:** `make limine` builds pinned 12.9.6 from source (the holder allowed building core downloaded source, 2026-11-03); otherwise the 11.4.1 UEFI binary is fetched, sha256-checked (§9), UEFI only.
- **`.ova` target, since 2026-11-23** (`hull_export_ova`): a streamOptimized VMDK, OVF (SATA, E1000, NAT), ustar, descriptor first, content id fixed. **BIOS required** (a plain OVF means BIOS), so refused without `make limine`.
- **A pc machine's own disks, since 2026-11-27** (`hull_export_ova_disks`, `export_pc`, `cli/hull.c`): `-f FILE [NAME] X.ova` of a `(backend pc)` machine converts its disks (up to eight) to VMDK with an OVF of its memory, cpus, controller (i440FX IDE, else SATA), NIC, firmware, sound and tablet -- the reverse of `hull import --machine` (§4.14). Discs and floppies left out, said. **Refused:** boards, PowerPC, any machine but `pc`/`q35`, a non-image disk, a non-.ova target.

**A disk without a machine, since 2026-11-20: `(disk ...)` and `hull disk write FILE DEVICE|IMAGE`** (`cli/disk.c`), at the holder's asking for the HP G6 rescue stick:

```scheme
(disk
  (label dos)                                  ; or gpt
  (boot "/usr/lib/syslinux/mbr/mbr.bin")       ; the first sector's 440 bytes of code
  (partitions
    (partition (size "64M") (type fat) (active true) (loader syslinux)
               (volume "BOOT") (source "dir:./boot"))
    (partition (size "rest") (filesystem ext4) (features "^64bit" "^metadata_csum")
               (volume "RESCUE") (source "dir:./tree"))))
```

| Key | Says |
|---|---|
| `label` | `dos` or `gpt` (`active` as legacy-BIOS-bootable) |
| `size` | an image's; a drive is its own, one described larger refused |
| `boot` | MBR code, the first 440 bytes (file of 440, 446 or 512) |
| partition `size` | a size, or `rest` for the last |
| `type` | `linux`, `efi`, `fat`, `bios`, `swap` |
| `filesystem` | `ext2`/`3`/`4` (default), `vfat` (default for `efi`/`fat`), `btrfs` (since 2026-12-10), `none` |
| `features`, `volume` | `-O` of mke2fs or mkfs.btrfs; the label |
| `compress` | btrfs: `zstd`, `zlib`, a level after a colon, or `lzo`: the tree's files as written here, not what the system writes later, which is its `compress=` mount option |
| `source` | `dir:`, `tar:`, `pack:`, a stored ref |
| `owners`, `modes`, `devices` | lists of what a `dir:` source cannot say, as `hull media import` writes them beside it: an owner as a machine's `(owners FILE)`; `0700 root`; `c 1:3 0666 dev/null`, or `b`, or `p` for a FIFO |
| `subtree` | a directory of the source, its contents the partition's root |
| `without` | paths of the source left out; of a directory, what is in it, the directory kept to mount on |
| `loader` | `syslinux` (FAT, via mtools); `extlinux` (ext, installed by a hull vm, needs KVM), in `/boot/extlinux`, or `/extlinux` of a partition whose `subtree` is `/boot` |

- **Built in place:** each filesystem made at its offset straight onto the drive, no image copied (a copied image would leave old bytes under ext4's inode tables). Deterministic. EXTLINUX's partition is the exception, installed in an image and copied; onto an image file it is grown before the copy, since `resize2fs` on `FILE?offset=N` cuts a regular file to the filesystem's size, offset disregarded (fixed 2026-12-10: the disk came out short by what stood before the partition). Its filesystem has 4 KiB blocks, and what stands beside the loader is written over itself there, since mke2fs leaves a block of zeros out and EXTLINUX reads a file with a hole as an I/O error, Debian's kernel among them. A source with no `/boot` is one's contents.
- **Read back** after dropping the page cache: table, `e2fsck -fn`, each tree compared; a failing image is removed, a drive left and said.
- **A drive is the user's to write or refused**, and refused while mounted or swap; re-reading the table is root's, which the write says.
- **btrfs, with a `/boot` beside it, since 2026-12-10**, at the holder's asking for the same stick (inbox 20261210T1041Z):

  ```scheme
  (partitions
    (partition (size "512M") (active true) (loader extlinux) (features "^64bit" "^metadata_csum")
               (source "hprescue") (subtree "/boot"))
    (partition (size "rest") (filesystem btrfs) (compress "zstd:3")
               (source "hprescue") (without "/boot")))
  ```

  - `mkfs.btrfs --rootdir` as the user, no mount and no vm: it takes the owners it finds on disk, so it runs as root of a user namespace over an overlay where the tree's are given, which wants the user's range in `/etc/subuid` where any is not root's, and is refused without one. Compression wants a btrfs-progs with `--compress` (6.14 measured).
  - mkfs.btrfs reckons a tree uncompressed, and where the partition is smaller than that makes the filesystem larger than it, silently (6.14; the rescue stick's 3.4 GiB, inbox 20261210T1338Z). It is then made with `--shrink` and grown by hull, which writes the new size in the superblocks and the device's item (`grow_btrfs`); the kernel filled and scrubbed one clean. Rejected: `btrfs filesystem resize` in a vm, KVM and a kernel with btrfs for one number.
  - It takes no offset, so it is made in a sparse image at full size and what that holds is copied, also to a drive: btrfs reads nothing it did not write. Read back by comparing with the image, then `btrfs check` and `btrfs restore` of the image.
  - A part of a tree is a manifest of its own (`hull_store_part`), so tar, materialize and comparison take it as any.
  - Measured on a drive too (`make check-disk`): one full of 0xFF first, mounted and scrubbed clean by the kernel.
  - Not the same bytes twice: mkfs.btrfs has times and ids of its own. File capabilities are kept with the owners.
  - Refused: EXTLINUX on btrfs, which would want its install mounted and reads no zstd.
  - Rejected: a hull vm to make it, as EXTLINUX's, which would need KVM and a kernel with btrfs, where hull's own has none.
- **`hull media import` of a partitioned disk writes `disk.conf`**, so `hull disk write disk.conf DRIVE` remakes it -- equivalent, not exact (new filesystems; the exact disk is `hull media export`'s). An ext partition's owners, the modes its tree on disk cannot have (a directory is 0755 there, a file the user's to write) and its devices go with it since 2026-12-10, by `owners.pN`, `modes.pN` and `devices.pN` beside the tree: all were root's and 0755 before, `/root` and `/tmp` too. Its files' capabilities and sockets do not.
- **Not yet:** GRUB; Mode 2 discs and §3.10's other gaps; owners beyond a stored tree's.

**A projection that writes back and grows** (the holder's question, 2026-11-20), built as option (b):

| Option | Verdict |
|---|---|
| (a) qemu `vvfat` | rejected as writer (upstream calls writes unreliable); usable read-only |
| (b) hull's NBD server per filesystem | **built** |
| (c) ext4 image, journal diffed at syncs | its coarsest form is the pc class's write-back at power-off (§5.0) |
| (d) ublk | needs `ublk_drv`, which a user may not load |

- **Read:** a pc disk collection is served by `engine/media.c`'s map through `engine/nbd.c` over a socketpair, no image made; `hull media verify` reads the same way. Floppies and CDs still reassemble.
- **`(mutable direct)`:** writes kept per 4 KiB block in a sparse overlay; at power-off taken apart into the collection; writing nothing costs nothing.
- **Growth:** `(medium (type disk) (source "dir:…") (size "8G"))` serves zeros past the end; grown, never cut; an `image:` disk is never grown.
- **Live:** under direct, writes are taken into the files after 2 s of pause or 30 s of writing, swapped in whole -- lossless whatever the guest's filesystem state; at most a tenth of the server's time spent taking.
- **Format 2:** `regions.conf`, a sha256 per non-zero MiB, named by `media.conf`'s `(regions "H")`, beside the whole `(sha256 ...)` -- additive, so older hulls still read imports. `hull_media_take()` rereads only what changed; a prior it cannot match is taken whole.

The section as it stood on 2026-12-01 -- the measurements, the faults that shaped it and the reasoning in full -- is in `doc/journal.md`, *§3.13 as it stood, 2026-12-01*.

### 3.14 Why files beat loop-mounted images — the technical case

Hull supports image workflows fully (§3.9, §3.13). But the architecture's strength is the **strict separation of files from loop-mounted images**, and the case rests on mechanism, not taste:

**Safer.** Loop-mounting an image makes the host kernel's filesystem driver parse untrusted metadata — ext4/xfs/btrfs parsers are a notorious privilege-escalation surface, which is why mounting requires root, why rootless runtimes refuse it, and why auto-mounting images has been a recurring CVE class. A directory of files requires no filesystem parser at all: reading files is just reading files. Where Hull does need a mounted image format, it uses exactly one — read-only EROFS/composefs with fs-verity — a single, small, audited, unwritable parser instead of the full read-write zoo. And files are transparent to scanning, auditing, and integrity tooling; a block image is a blob those tools must be taught to crack open.

**Faster.** The host page cache dedupes at file granularity: twenty machines sharing a base tree over virtiofs/CAS hold **one** copy of each shared file in host RAM, while twenty loop-mounted images cache twenty copies of the same bytes — the kernel cannot know identical blocks in distinct block devices are identical. Files avoid the fs-in-file-on-fs stack: no nested journaling (journal-on-journal write amplification), no image-internal fragmentation, working host readahead, reflink/hardlink dedup for free. And directories have no size: no pre-allocated disk, no full-disk-inside-half-full-image waste, no resize2fs ceremony, no fsck of a 40 GB blob after a crash.

**More useful.** Files are *shareable between machines while live* — the same read-only tree mounted into many VMs and containers simultaneously, which a block image fundamentally cannot do safely (multi-attach of writable images corrupts; even read-only multi-attach is fraught). Files are incrementally backed up by any tool ever written — rsync, borg, git, tape — at file granularity, where an image is an all-or-nothing blob whose smallest change invalidates the whole artifact for dumb tools and demands specialized block-diffing for smart ones. Files are indexable, greppable, deduplicable, patchable in place, diffable across versions and across *machines*. Every one of these properties exists because the unit of storage matches the unit of meaning.

The design consequence, stated once: **block projections are a border facility for consumers that genuinely need block semantics (§3.9) — never the resting state.** Data at rest in Hull is files; images are made on demand, used, and discarded.

### 3.15 Flash for embedded update testing — NOR built 2026-12-05

**Built, the holder's word 2026-12-05: "we should have flash testing too".** First recorded 2026-10-22 at the holder's asking, "write it down as this may need doing later".

**What is built: a NOR flash, `(media (medium (type nor) (source "image:./flash.img")))` on a vm or emu machine, x86 on q35 or arm64 on virt (arm64 since 2026-12-06, on hull's own arm64 kernel: Debian's has neither phram that UBI takes nor CFI).** The file -- a power of two from 1 MiB, erased in 128 KiB blocks -- is mapped by qemu as shared memory (`memory-backend-file,share=on`) behind an `ivshmem-plain` device, and the agent makes it the guest's `/dev/mtdN`, named `flash0` and on, with `phram` over that device's BAR, loaded by the agent with its devices (`hull.flash=N` on the kernel's line, the ivshmem devices taken in PCI order, which is the media's). Each store the guest makes is in the file at once and in order, so **killing the machine is a power cut**: what the flash had finished writing survives, and nothing more. **`hull stop --power-cut ID` is that cut**, since 2026-12-05: a `cut` request, the engine's new `power_cut` op (appended to `hull_engine_ops`), qemu killed with the guest told nothing -- where `hull stop` has the agent sync and power off, which would flush exactly what a cut test means to lose. The pc engines have it too, their emulator killed as a plug pulled. An engine without the op says so ("that engine has no power to cut"). Up to four; JFFS2, `flash_erase` and the rest are the guest's own (`mtd-utils`).

**Measured 2026-12-05, which decided it** (level 1 below, cut by `kill -9` of qemu at 5 to 20 s into a writer, attached and checked after each): **block2mtd** over a virtio disk, UBI and UBIFS on it -- UBIFS unmountable after the third of three cuts ("no UBIFS nodes found at the log head LEB 4:0, possibly corrupted"): block2mtd programs into the guest's page cache and writes back later, so a cut drops writes the filesystem was told were done, which real flash never does. **phram over shared memory**, JFFS2 on it -- fifteen cuts, every synced file whole, no CRC or node error. block2mtd stays good for functional tests, not power-cut ones.

**UBI and UBIFS on hull's own kernel, since 2026-12-06.** Linux's `phram` gives its MTD a write-buffer size of 0, which UBI refuses ("bad write buffer size 0 for 1 min. I/O unit") -- in v6.12 and on master as of 2026-12-06; `slram`, the other MTD over memory, the same. So `make kernel` patches it (`kernel/phram-writebufsize.patch`, 64 bytes, mtdram's default; kernel patches apply once to a tree that lacks them) and builds MTD, phram, UBI, UBIFS and JFFS2 as modules, which the engine stages for the agent alone, the agent's own drivers being built in; a flash machine boots hull's kernel where it is built, on q35, and the host's otherwise, where JFFS2 is what works. The patch is the kind upstream would take, a one-line driver fix; sending it to linux-mtd is the holder's, ready since 2026-12-10 on mtd/next 921ae7b784ed: built and tested there, its changelog saying what Claude did, as Linux's `generated-content.rst` asks and the holder wants; an AI signs nothing off.

**Not yet:** NAND (`nandsim` keeps nothing across a reload), and faults by spec (a cut at the Nth program, bad blocks), which the guest's stores going straight into shared memory leave the host no place to count; a cut is at a moment, by `hull stop --power-cut`. arm64 measured 2026-12-06: UBIFS on hull's arm64 kernel under emu, six cuts, all clean. The question was how to test full-system updates of embedded devices realistically against NOR, NAND or eMMC, which qemu models only thinly. What a realistic test exercises is the update tool's own path, RAUC, SWUpdate or Mender over MTD, UBI and UBIFS or over an eMMC's boot partitions, and above all a power cut partway through an update, survived across the reboot. Three levels, cheapest first:

1. **In a vm, with what the host's kernel already has.** Measured on this host, 6.12: `nandsim`, `mtdram`, `block2mtd`, `ubi`, `ubifs` and `mtdblock` are modules, so a hull vm loads them since the guest has the host's modules (§4.11). `nandsim` takes a chip's ID bytes for its geometry and injects bad blocks, bit flips, and pages or blocks that fail after so many writes, erases or reads; UBI's debugfs adds emulated power cuts, bit flips and I/O failures; `block2mtd` makes a NOR-like MTD of a block device; an eMMC's user area is a virtio disk with partitions. **The weak point is the power cut**: the flash's state has to outlive the guest, as `nandsim`'s cache file on a disk image, and whether killing the vm loses exactly what a cut to real flash loses, no more and no less, is unmeasured. That measurement comes first, and decides level 2.
2. **A hull medium for flash**, a `(medium (type nand|nor|emmc) …)` (J.4) with its geometry, its image a file on the host, and faults to inject by spec, power cut at the Nth program or erase among them, so that a test is a spec rather than a script.
3. **Through the bootloader**, for U-Boot's environment, boot counting and falling back after a failed boot: a board model with firmware, as qemu's ARM `virt` gives, with real CFI NOR in `pflash` kept in a host file and SD or eMMC through an SDHCI controller. This host's `qemu-system-x86_64` 10.0 offers `sdhci-pci` and `sd-card` and no eMMC device; `qemu-system-aarch64` is not installed here.

**eMMC: qemu has one, corrected 2026-12-06 at the holder's prompting.** Level 3 above said this host's qemu "offers no eMMC device"; it has one, `emmc`, unlisted by `-device help` because 10.0 marks it not user-creatable ("Reason: Soldered on board", only Aspeed's BMC boards make it), with `boot-partition-size` and `boot-config` and no RPMB. **From qemu 10.2 it is creatable on the command line and has RPMB** (`rpmb-partition-size`, `auth-key`), behind `sdhci-pci` on any machine, the image holding boot0, boot1 and the RPMB area before the user area (read from qemu's `hw/sd/sd.c` at v10.1.0, v10.2.0 and v11.0.0). This host runs Debian's 10.0.13; `excalibur-backports` has 11.1.3. **Built 2026-12-06, the holder's word "You can install a newer qemu": `(media (medium (type emmc) (source "image:./emmc.img") (boot "4M") (rpmb "512K")))`** on a vm or emu machine, x86 or arm64: one eMMC behind `sdhci-pci`, its image the two boot partitions (4 MiB each where not given), the RPMB area (none where not given), then a user area of a power of two, which qemu insists on -- a file of another size is refused naming the size it wants. `make qemu-emmc` builds qemu 11.1.4 beside hull (`$(BUILD_DIR)/qemu-emmc`, its tarball pinned by sha256), which such a machine runs; else the host's where it is 10.2 or later, else it is refused saying so. The guest has `mmcblk0`, `mmcblk0boot0`, `boot1` and `rpmb`, on hull's kernel (MMC, SDHCI and its PCI driver built as modules, staged as a flash's are) or the host's. Written with `cache=directsync`, so a write the guest was told is done is in the file at once, and `hull stop --power-cut` is its power cut. Measured: each region's marker read back at its place, EXT_CSD giving 4 MiB boot partitions and 512 KiB of RPMB, writes to boot0 and the user area at their offsets in the file.

**eMMC's hardware partitions were the part nothing modelled, as first written.** An eMMC splits its one flash array through its EXT_CSD register: two boot partitions, an RPMB area for replay-protected authenticated writes, up to four general-purpose partitions, and an enhanced (SLC-mode) area of the user partition. Partitioning is set once, finalised by `PARTITION_SETTING_COMPLETED`, and takes effect at the next power cycle. Linux shows the result as `mmcblk0boot0`, `boot1`, `mmcblk0rpmb` and `mmcblk0gp0` to `gp3`; `mmc-utils` and the update tools drive it through the `MMC_IOC_CMD` ioctl, RAUC's `boot-emmc` slots flipping `BOOT_PARTITION_ENABLE` for A and B. Linux has no simulator for an eMMC as it has `nandsim` for NAND. Upstream qemu has an eMMC card model in its SD code, made for ARM BMC boards, with boot partitions, and RPMB work followed; which release carries which was not checked, and the general-purpose partitions, the enhanced area and the one-time partitioning flow are not believed modelled. **The way to it is extending qemu's model:** EXT_CSD's settings mapping regions of one backing image to boot, general-purpose, user and RPMB, switched by `PARTITION_ACCESS`; the once-only settings kept in a file beside the image so that a vm's restart is the power cycle that applies them and they cannot be made twice; RPMB's key, write counter and HMAC; and write-protect groups and the boot partitions' power-on write protection where an update relies on them. qemu's SD bus has no out-of-process interface, so this is a patch to qemu, carried against a vendored qemu and offered upstream whole, as beerssh's `vterm-patch/` is for libvterm. **The cheap stand-in**, separate virtio disks named for boot0, boot1 and the general-purpose partitions, tests an update that only writes named devices, and cannot exercise the EXT_CSD ioctls or RPMB that the eMMC paths of the update tools use.


**The disk writer's lens, 2026-11-20, the holder's note:** `hull disk write` knows where every file's bytes land and what each tool writes; the same knowledge, kept per erase block or per zone, is what a flash-aware projector needs -- which writes a firmware update causes, how many erases, whether an SMR or zoned disk's sequential-write rule holds -- so raw flash and SMR disks are this section's natural next consumers of §3.11's structure-plus-patch, flash device firmware among them. A design note, not planned.
---

## 4. The spec: `hull.conf`

One file describes a machine. Multi-machine files, compose-style, are the same schema under `(machines (<name> …) …)`.

```scheme
(machine
  (source "registry.example.com/webapp:2.1")  ; an image ref…
  ; (source "dir:./rootfs")                   ; …or just a directory of files (§3.7)
  ; (mutable direct)                          ; direct | overlay (dir sources default to direct)
  (arch host)                    ; host | amd64 | arm64 | riscv64 | s390x … (foreign arch ⇒ emu, or ns+binfmt)
  (command "./server" "--port" "80")
  (workdir "/app")
  (env (RUST_LOG "info"))
  (env_file ".env")              ; optional, gitignored secrets

  (ports (port (host 8080) (guest 80) (proto tcp)))
  (volumes
    (volume (host "./data") (guest "/var/data") (mode rw))
    (volume (host "./cfg")  (guest "/etc/app")  (mode ro)))

  (cpus 2)
  (memory "2G")

  (backend ns)                   ; a CLASS (ns | vm | emu) or a CONCRETE ENGINE
                                 ; (docker, qemu, virtualbox, vmware, …) — the only line that changes;
                                 ; a class picks the host's default engine of that class

  (ssh true)                     ; Hull provisions sshd + your authorized_keys, all backends (§8.1)
  (restart on-failure)           ; consumed by the systemd generator, not a daemon

  (security
    (readonly_root true)
    (no_new_privs true)          ; default true
    (verity false)               ; fs-verity: a stored tree's files checked as read (§3.2)
    (allow))                     ; additive capability grants (ns) / device passthrough (VMs)

  (tuning
    (vm                          ; CLASS-level tuning: applies to whichever vm engine runs
      (profile micro)            ; micro (microVM; qemu & native engines) | full (full machine type)
      (kernel bundled))          ; bundled | hull | fetched | image | "path:./bzImage"
    (qemu                        ; ENGINE-level tuning: overrides class-level when this engine runs
      (accel auto)               ; auto | kvm | tcg
      (transport auto)           ; auto | vsock | serial | uart: the agent's channel
      (share auto)               ; auto | 9p | virtiofs: how a tree reaches the guest
      (iommu false))             ; true: an intel-iommu in the guest, for vfio-pci
    (virtualbox
      (gui false))
    (emu                         ; emu class (qemu with accel=tcg); adds emulation tuning
      (cores_scale 2)            ; over-provision vCPUs to claw back TCG speed
      (boot_limit 300))          ; seconds the agent may take to answer under TCG
    (ns
      (binfmt false))))          ; opt in to qemu-user for foreign-arch sources (matrix: emulated)
```

Design rules: the `(machine …)` form is **backend-neutral by definition** — nothing may appear there that can't be expressed on every backend or cleanly rejected by the capability matrix. Backend-specific tuning is quarantined under `(tuning …)`, where entries may be named for a *class* (applies to any engine of that class) or a *concrete engine* (overrides the class entry); entries not applicable to the selected backend are ignored with a warning. The complete key inventory is Appendix J.

### 4.1 Syntax: s-expressions, not TOML

**Decided 2026-10-09: hull's own file formats are s-expressions, in files named `*.conf`.** That covers the machine spec (`hull.conf`), the build form, media sidecars (`media.conf`, `bad-sectors.conf`), host policy (`policy.conf`), per-machine state (`state.conf`, `spec.resolved.conf`) and the readable view of a manifest (A.1). Tool configuration carried from elsewhere, such as `.style-gate.toml`, is not a hull format and is unaffected.

TOML was never chosen deliberately: it was what the planning draft wrote in, and no reason for it was recorded. The holder's reason for the change is familiarity: TOML was new to them, and s-expressions are known to substantially more people. The technical case points the same way:

- **The parser is small enough to own.** A complete s-expression reader in C is a few hundred lines with no dependency, where TOML means vendoring a library. That matters twice: for the core, and for the guest agent, a static binary with no libc (Appendix B).
- **Nesting is uniform.** Multi-machine files, build steps and per-engine tuning nest the same way at every depth. TOML spreads one machine across headers that repeat its full path (`[machines.db]`, then `[machines.db.backend.vm]`) and expresses a list of tables as `[[build.step]]`, its least obvious construct and the one hull would lean on most.
- **One family serves both reading and hashing.** Canonical s-expressions (Rivest's SPKI form) length-prefix every atom and allow no optional whitespace, so a value has exactly one byte encoding. TOML could not be hashed reliably, which is why the draft paired it with CBOR; with s-expressions the readable form and the hashed form are two spellings of one format.

The conventions, settled with the decision and followed by every example in this document:

- **A record is a list of `(key value…)` entries**: `(machine (source "dir:./rootfs") (ssh true))`. A key takes zero or more values, so `(command "./server" "--port" "80")` is a list and `(allow)` an empty one.
- **A list of records is a plural key holding singular entries**: `(ports (port …) (port …))`, `(volumes (volume …))`, `(media (medium …))`, `(steps (step …))`, and `(copy (path …))` for what a build step copies in.
- **A map whose keys the user chooses has the same shape**, the name standing as the key: `(env (RUST_LOG "info"))`, `(machines (web …) (db …))`, `(secrets (db_password …))`.
- **Atoms.** Numbers are bare (`8080`). Strings are double-quoted (`"./data"`), and so are sizes and durations (`"2G"`, `"7d"`) and anything carrying a scheme prefix (`"dir:./rootfs"`). Enumerated values are bare symbols (`ns`, `rw`, `on-failure`). Booleans are the symbols `true` and `false`, recognised as booleans by the schema rather than by the reader. A comment runs from `;` to the end of the line.
- **Keys are `snake_case`**, as `code-style.md` requires of every name this project defines; they become field ids and `--accept` tokens, which cannot be renamed later.
- **Per-backend tuning lives under `tuning`, not under `backend`.** The TOML draft put it at `[machine.backend.vm]` beside `backend = "ns"`, which TOML itself rejects, since one key cannot be both a string and a table. As separate keys, `(backend ns)` and `(tuning (vm …))` sit side by side.

Rejected, so the comparison is not repeated:

- **TOML** -- specified types and an INI-like flat file are real strengths, but deep nesting is awkward, a C parser is a dependency, and it needs a second format for hashing.
- **INI** -- no standard, no lists, no nesting; `ports` and `volumes` would need a home-made encoding.
- **JSON** -- no comments, and noisy to write by hand.
- **YAML** -- a very large specification, implicit typing (`no` reads as false, `3.10` as 3.1), and meaning that depends on indentation.
- **systemd unit syntax** -- familiar, but no typed lists and no nesting.

**The files are data, never code.** No evaluation, variables, includes or conditionals: the reader refuses anything that is not a datum. This is not a new rule but an existing one applied to the new syntax. The planner must see every field to check it against the capability matrix (§6), which is also why the Vagrant dialect rejects arbitrary Ruby (§9). It needs stating because s-expressions invite exactly that growth, as Guix's configuration did.

**Decided 2026-10-09 as well: canonical s-expressions replace CBOR everywhere the draft used it.** That is the manifest's hashed and signed form (A.1), the guest agent's messages (B.2), and so the encoded buffers that cross the engine ABI, which are defined as the manifest's encoding (`hull_engine.h`). One reader and one writer serve every byte format hull defines. Rivest's syntax lets a length-prefixed atom (`4:root`) stand anywhere an ordinary atom can, so a reader that accepts it parses the canonical form and the readable form alike; hull's reader accepts it.

### 4.2 The reader: situ frames, hull walks

**Decided 2026-10-09: the reader is generated by situ.** `sexpr/readable.situ` and `sexpr/canonical.situ` each describe one form, and situ generates C that frames it: its kind and extent, whether a string, comment or octets reached their closing byte, and whether a canonical length is minimal decimal with its bytes inside the buffer. situ is a submodule at `situ/`, the tree's root as every vendored sibling sits since 2026-11-23 (`vendor/situ` before, moved at claude-guidelines' asking, harmonization.md's rule that day; a build tree made before rebuilds once by itself, the Makefile taking the old paths in its `.d` files as gone and rerunning qmake when `build/qmake-paths`, the paths qmake is given, changes), pinned to a commit its remote has, and the build calls `situ/bin/situc` by path: the packaged `/usr/bin/situc` is from 2026-08-05 and prints the same `situc 1.0` as the source tree, so nothing would show an old one running. fmake ran that packaged situc on hull until its section 402, which now looks in declared submodules. Its section 404 (`e786d4d`) then let `agent/message.situ` win over situ's example of the same name rather than asking hull to rename a file in situ's checkout. fmake's section 414 (`281a713`) then stopped compiling the schemas of situ's own examples, whose only requesters were situ's own test programs, so a run asks situc for hull's schemas alone. `fmake.toml` carries the one thing fmake asked for, `HULL_VERSION` read from `VERSION`. Measured 2026-10-16 in a clone with fmake at `b683bd8`, it then stops on three things the Makefile says per schema and `[situ] flags` can only say for the whole tree: `--layer frame` for `agent/message.situ`, whose `message_frame.h` `agent/framing.c` includes; a `--prefix` per schema, without which `sexpr/sexpr.c` meets `situ_form_view` twice; and the `-include` of a view header for situ's finding 18, gone since situ fixed it in `b186326`. That was signalled to fmake's inbox. **fmake builds hull since 2026-10-21,** by fmake's answer of that day: `fmake.toml` now gives each schema a `[generate.*]` rule carrying the Makefile's situc options, for which fmake's own schema pass stands down. `[target.agent]` names the agent `hull-agent`, beside `hull`, where the qemu engine looks for it, and links it `-static`, as the Makefile does, for an initrd with no libc. Measured in a copy of the tree with fmake at `5ce637f`: `hull` and `hull-agent` built, exit 0, and the fmake-built `hull` passing the store suite, 28 cases, and the cli suite, 217, with the probe from make, and the qemu suite, 110, its machines booting the fmake-built `hull-agent` as their init. `[target.nss]` builds the NSS module, from fmake's second message of that day: `libnss_hull.so`, its soname `libnss_hull.so.2`, the name glibc loads and `make install-nss` installs it as, exporting the same six `_nss_hull_` entry points as the Makefile's, its hidden visibility an `@cflags` in the file, since a shared target takes no `cflags`; the NSS suite passes on it, 19 cases, under its soname. That module also found an fmake fault, fixed there: it added Mozilla's `-I/usr/include/nss` for `<nss.h>`, which then no longer meant glibc's. fmake builds no test programs by default. The packaged `/usr/bin/fmake` of that day, `5af02348`, still compiles every schema in the tree, the vendored situ's `std/kernels.situ` among them, and stops on it, so the line in the README wants an fmake of `b0eaafe` or later. The per-schema key hull asked for exists since fmake's `50a2151`, `[situ.NAME]` with `schema` and `flags`, a schema's flags replacing the tree's; measured there on this tree, five such tables in place of the `[generate.*]` rules reached situ's finding 18 and no further, and could not say the per-schema `-include`; the finding is fixed, so nothing now holds the `[generate.*]` rules but that they work. `[target.nss]` is a `kind = "module"` named `libnss_hull` with `version = "2"` since 2026-10-23, fmake recording a module's soname from its version since its `b0eaafe` (its message of 2026-10-22): `libnss_hull.so`, soname `libnss_hull.so.2`, the same six `_nss_hull_` entry points, and no stray `nss_hull.pc`, which `kind = "shared"` wrote; measured in a `git archive` copy with fmake at `d61b7cf`, the NSS suite passing on it, 25 cases, with the fmake-built `hull`.

`sexpr/sexpr.c` is the rest, and the split is situ's own. A generated list check validates neither the list's elements nor that it reached its `)`, and says so: both are left to the caller, as for any run of structs. So `hull_sexpr_open()` walks every form with an explicit stack, asks situ to frame each one, and nothing else may read a document until that walk has passed. The walk is also a second witness: where situ's extent for a list and the `)` the walk found disagree, the document is refused rather than believed. **Each list is judged once, since 2026-11-02, and a passed document is read without being judged again.** The walk framed every list by situ at its `(` as well as at its `)`, and a list's framing is its whole extent's, so every byte was judged at both ends of every list it is nested in; and reading a document after open framed each form by situ again. A manifest of 30,115 entries, 5.9 MB, took 7.8 s to open and 3.8 s to walk, so `hull manifest show` took 12.5 s and a pack of that tree 45 s. Now a list is framed by situ once, whole, at its `)`, the walk's witness unchanged -- the `(` frame only said that a list began, which the byte says -- and `hull_sexpr_open()` marks a document it passed, `checked`, which only it sets; a checked canonical document is read by stepping over its tokens, each atom by its length, every one of them judged by both witnesses already. Measured on that manifest: open 4.1 s, walk 0.07 s. What open still costs is situ judging each list whole once, the witness itself, left as it is. Held by `test/sexpr_test.c`, its 109 cases and every refusal's offset unchanged.

**A passed readable document too, since 2026-11-09.** The fix above was canonical's alone: a readable form, every hull.conf's, was still judged by situ whole each time a reader stepped onto it, and the spec check steps onto a machine's entries once for each key it looks for and once for each name after it in a map. Found by `spec_fuzz`'s slowness, about 70 inputs a second: checking a `(machines …)` file of 160 machines, 16 KB, took 0.69 s, and of 640, 9.9 s; `hull plan` of 160 took 2.7 s and of 250, the most a file may hold, 4.6 s. Now a checked readable document is read by its tokens as canonical's is -- a string to its unescaped quote, octets and a comment to their closing byte, a symbol to the byte before whitespace, a paren, a quote or a `;`, readable.situ's rules -- the check 38 ms and 0.28 s, and `hull plan` 1.0 s and 1.2 s, linear now at about 6.5 ms a machine, mostly the plan's own canonical writing. **The proof is a third witness kept running:** `spec_fuzz` frames every form of each input that opens both ways, by the tokens and by situ with the mark taken off, and stops on any difference; escapes ignored by the token reader, it stops on its first seed. A map's duplicate-name check still compares each name with every one before it, cheap now at a file's 256.

What the reader enforces beyond §4.1's conventions:

- string escapes are `\\`, `\"`, `\n` and `\t`, and no others;
- `#…#` octets hold an even number of hexadecimal digits, either case;
- a `;` comment runs to a newline and must have one, on the last line too, because situ's `until` has no end-of-input alternative;
- lists nest at most 32 deep in either syntax (`HULL_SEXPR_MAX_DEPTH`); situ bounds the same depth, counted in structs;
- a canonical document holds exactly one form and nothing after it.

Measured, by `make check` and by sabotage in a scratch copy of the tree:

- `test/sexpr_test.c` runs 66 cases and checks every refusal's offset as well as its status. Dropping `[escape]` from the schema, removing the unclosed-list check, removing the escape whitelist and breaking the witness comparison each fail the cases aimed at them.
- That last sabotage proves the comparison runs on every list. No case yet makes situ and the walk genuinely disagree, so it is a guard that has been seen to run, not one seen to catch.
- The walk's own depth limit cannot be reached while situ's nesting bound holds: situ refuses 33 levels first, and with the walk's check removed the suite stays green. It stays because it bounds the walk's fixed-size stack, and is what stands between a situ that stopped counting and an overflow.
- `make contract` compares each schema's capability map, committed beside it, against situ. A situ update that changes what a form costs to frame or reach fails there before it reaches the reader; altering a committed map was seen to fail it.

**situ was told what adopting it found**, in situ's suggestion file for hull: nine findings, four of which reproduce on situ's own example. A list closed after whitespace gains a phantom empty element; the example frames an escaped quote as two forms; a run of structs never has its terminator checked; and `situc verify` reports bytes as conforming whose elements it never validated. The reader does not depend on any of them: it skips leads itself before deciding between an element and a `)`, the schema carries `[escape]`, and the walk checks every terminator. A fixed situ leaves it correct.

**The canonical writer is built on situ's build layer, decided 2026-10-09.** The holder first chose to have situ build the rung rather than hand-write a writer meanwhile (situ findings 10 and 11); once situ built a run of structs the caller has encoded (situ `ce7aa67`) and then variants, the holder chose to write it. `sexpr/writer.c` has three calls, each appending at `*at` in the caller's buffer and moving `*at` only on success. `hull_sexpr_put_atom` and `hull_sexpr_put_list` write through situ's generated `atom` and `list` builders, from `sexpr/canonical.situ` at the edit layer. `hull_sexpr_put_sorted` appends a record's entries sorted bytewise by key and refuses a key given twice, which is hull's (A.1). A list is built from the inside out: its elements are written first, into a buffer of their own.

- **Every result is read back** with `hull_sexpr_open` before `*at` moves, because situ's list builder validates the list and not its elements. It returns success for `( 1:a)`, the unclosed `((1:a)` and the non-minimal `(01:a)`, which went to situ as finding 17. The read-back is also what makes the writer refuse a 33rd level exactly as the reader does.
- **situ's variant builders are not used.** A canonical form's first byte is its own arm, so the list and atom builders plus the read-back already do what their arm check does.
- **The edit header** generated beside the builders is still not compiled (finding 10), and nothing includes it.
- **`hull_sexpr_to_canonical()` turns a readable form into canonical form** (`sexpr/convert.c`), since A.1 says "the readable form parses to the canonical one with no help". Symbols, strings and octets become atoms of their bytes. The one rule beyond that is order, and the shape decides it. A list opening with an atom whose other elements are all lists opening with atoms, no two alike, is a record, and its entries are sorted. Any other list keeps its order: arguments, and plural lists like `ports`, whose items share a key. For J's shapes this is exact: §4.3's check refuses a key given twice in a record, and a plural list repeats its singular key. Every piece goes through the writer, so it is read back as it is made. `test/sexpr_test.c` holds 15 conversions to exact bytes. In a scratch copy, breaking the sorting, the plural rule, the atom head, the decoding of values or the room check each failed it; the atom head failed only after a case for a list-headed list was added.
- **Measured:** `test/sexpr_test.c` gains 28 cases for exact bytes, `*at` left alone on every refusal, ordering with a key that prefixes another, and depth 32 against 33. Sabotage in a scratch copy fails the cases aimed at the read-back, the overlap check, the duplicate check, the prefix rule and the space check. Removing the check of each entry before placing it made the suite loop rather than fail, so the placing pass now checks each entry itself, and both test programs bound themselves with `alarm(60)`.


### 4.3 The spec check: Appendix J as tables

**`spec/spec.c` holds a `hull.conf` to Appendix J**, as the first part of Phase 1's spec parser (§12). `hull_spec_open()` reads the file with the readable reader, then walks every form against tables, one per record, of keys and their value types. A key added to J is a row in a table, not a function. Like the reader it copies and allocates nothing: a spec is the reader's document plus where its top-level `machine`, `machines` and `build` forms are, and `hull_spec_find()` hands out an entry for the reader's own calls. Every refusal carries an offset, line and column, and the key's path as written, such as `machine.ports.port.host` or `machines.web.env.RUST_LOG`.

What it refuses is everything J lets a file decide alone: an unknown key (J.8), a key or name given twice, a required key missing, a value of the wrong kind or count, and a value outside its set or form. What it leaves to the planner is what needs a backend or a manifest: whether an engine supports a field (§6), and the defaults the manifest supplies (`command`, `workdir`).

J left these open, so the check settles them, and each is a row to change if it is wrong:

- **Optional where J gives no default:** `port.proto`, `volume.mode`, `secret.expose`. The Appendix D example omits `proto`. `medium.type` and `.source`, `port.host` and `.guest`, `volume.host` and `.guest`, `path.from` and `.to`, `step.name` and `build.base` are required.
- **Forms:**
  - A size is digits above zero, then `K`, `M`, `G`, `T` or nothing (`"2G"`).
  - A duration is digits above zero, then `s`, `m`, `h`, `d` or `w` (`"7d"`).
  - A count (`cpus`) or port is minimal decimal, from 1; a port stops at 65535.
  - `cores_scale` is a positive decimal, `1.5` allowed.
  - `boot_limit` is a count of seconds, the time a guest under emu may take to boot to its agent: 300 by default, since 2026-11-11, where a vm under KVM has 60. An amd64 kernel inside an emulated arm64 measured 527 s to its root mount, which `check-arm64-host` gives its machine room for; a slow board running a foreign arch may need more than five minutes as well.
  - Guest paths, `workdir` and `discard` are absolute.
  - `medium.source` and a secret's `source` must carry one of the schemes J lists. `machine.source` need not, because a bare string is an image ref.
- **Names:**
  - A machine's name and `hostname` are DNS labels, since both become `<name>.hull`.
  - An `env` name is letters, digits and `_`, not starting with a digit.
  - A secret's name is letters, digits, `_` and `-`, because it becomes one path component under `/run/hull/secrets/`.
  - `arch`, `backend`, `fidelity` and a medium's `type` are lowercase words.
  - `allow` takes any symbol, since a PCI address is a device id.
- **`refresh` needs `(network true)`**, the one rule across keys, which J states.
- **A file** holds `machine` or `machines`, not both, and `build` beside either or alone. `(machines)` must name at least one.

**Open: `tuning` and plugin engines.** J.5 defines entries for `vm`, `emu`, `ns`, `qemu` and `virtualbox`. The check refuses `docker`, `vmware` and `hyperv` as reserved, and any other name as unknown. But the engine set is open (§5.0), so a plugin's tuning keys will need a schema from somewhere, presumably its capability declaration in `hull_engine.h`. Until that exists, a plugin engine cannot be tuned.

**Open: J says its schema "will be a situ description", and for the readable file that does not fit situ as it stands.** situ describes bytes in a fixed order. A readable record takes its keys in any order, with whitespace and comments anywhere. A manifest's canonical bytes fit, which is why A.2 could become `manifest/manifest.situ`, and a canonical `spec.resolved.conf` would too. Until it is decided whether the readable inventory is generated from a description, these tables are the inventory.

**Every ```` ```scheme ```` block in this document is a whole `hull.conf`**, and `make test` holds it to the check: `test/spec_test.c` reads `project.md` and opens each one. It fails on fewer than four, the count when it was written, so a missed block cannot pass as an empty scan. The §3.10 media example had no `source` and gained the dir source its own prose names.

**Measured:** `test/spec_test.c` runs 113 cases, each refusal checked for its status, offset and path. In a scratch copy, sabotaging each of the twelve checks failed the suite: duplicate key, missing key, unknown key, choice, port range, the refresh rule, duplicate name, the path, the size rule, the label rule, the entry head and the extra value. Giving the example scan a file with no blocks failed it too.

### 4.4 The matrix: a machine against one engine's column

**`plan/matrix.c` resolves a checked machine against one engine's capability declaration**, the step §6 calls "consulted at plan time". `hull_matrix_resolve()` takes a machine, either `(machine …)` or a named entry of `(machines …)`, together with the engine's `hull_capabilities`, the class the engine runs it as, and the user's `--accept` tokens. It reports every field the machine asks for, in the order the spec writes them, as native, emulated, accepted, rejected or ignored, so `hull plan --explain` can print the lot. A field the engine does not declare is rejected, never ignored (§5.0). A class the engine does not implement is refused before anything is reported.

**Field ids are derived from the spec as written**, which is where `hull_engine.h` said the list lives:

- **Below the machine, a key's id is its path:** `command`, `security.readonly_root`. For a `tuning` entry it is J.5's form, `vm.profile`, without `tuning.`.
- **A value chosen from a set is carried in the id:** `projection.block`, `on_disconnect.keep`, `vm.profile.micro`, `qemu.accel.tcg`. An engine can then support one choice and refuse another, as virtualbox must refuse `vm.profile.micro` (J.5). `vm.kernel` carries `bundled`, `image` or `path`.
- **`source` carries its scheme and its mutability:** `source.dir.direct`, `source.ref.overlay` (`ref` is a bare image ref). This is what lets docker declare a dir source in place emulated and one under an overlay emulated differently (§5.0). `mutable` is folded into it, with J.1's default where it is not written.
- **Each `fidelity` need is a field:** `fidelity.inotify`.
- **`false`, and a list with nothing in it, ask nothing.** Numbers and strings ask for the key itself: `cpus`, `memory`.
- **`ports`, `volumes`, `env`, `secrets` and `security.allow` are asked for once, by key.**
- **`backend`, `restart` and `env_file` are hull's own:** the first chose the engine, the systemd generator reads the second, and the core folds the third into `env`. They are reported native without being looked up.

Two keys are checked against lists the declaration already has rather than against ids:

- **A medium's type is checked against `media_types`**, since J.4 says so. The key is looked up as `media`. `hull_engine.h` used `media.cdrom` as an id example, which would have been a second way to say the same thing, and it is gone.
- **An arch is a class's question before it is an engine's.** The host's own asks nothing, written as `host` or by name, which is why the matrix is given the host's arch. Any other is refused outright for `ns` and `vm`, which share the host's kernel or accelerate it (§6), **unless an `ns` engine declares the entry `arch.ARCH`**, which it then runs as that entry says -- chroot's, since 2026-10-30, emulated, translated by qemu-user (§5.3, below). For `emu` it must be in the engine's `arches`. A per-engine list alone was wrong: qemu lists foreign arches for emu and would have offered them to vm as well. An entry rather than `arches` for ns, because what ns does with a foreign arch is not what emu does -- the kernel stays the host's -- and the plan has to say which.

**`--accept` tokens are their own field.** §6's rule 1 lets the user honour a rejection, and `hull_cap_entry` gained `accept` for the token that does it. The draft had put the token inside the free-text `note`, which would have had to be parsed out. A rejection with no token cannot be honoured.

**`tuning`** applies an entry that names the class the engine runs the machine as, or the engine itself, and `vm`'s under emu as well. §4's example calls emu's entry the one that "adds emulation tuning", and §5.3 gives emu "same profiles, same kernel strategy". Any other entry is reported ignored, the warning §4 promises. J.5 also says an engine's entry overrides its class's, but no key of J sits under both, and §4.3's check refuses any other key. Nothing is there to override yet, so there is no code for it until a key is shared.

Open, each for the planner's next step:

- **A foreign arch on ns, since 2026-10-30, is an entry, not `(ns (binfmt true))`.** The design had a tuning key to say "only with binfmt"; it is not needed, since the engine that can run one declares `arch.ARCH` emulated and the plan says so for every machine that asks, and nothing on the host has to be set up for it: **chroot registers qemu-user in the machine's own binfmt_misc**, rootless (below, *A foreign arch on chroot*).
- **Choosing the engine is §4.5's.** What an engine's `create()` receives, the plan itself, comes after both.

**The matrix judges what it is given and supplies no defaults.** §4.7's plan writes them in first, so through `hull plan` a default asks of an engine what the same value written would.

**Measured:** `test/matrix_test.c` runs 37 cases against two made-up columns, shaped like §5.0's qemu and docker. Each case states every field it expects reported, so an extra field fails as surely as a missing one. In a scratch copy, sabotaging each of thirteen rules failed the suite: undeclared rejected, a token honoured, a token required, the class check, ignoring other tuning, `false` asking nothing, the choice in the id, the source's default mutability, arches, media types, `allow`, the returned status, and hull's own keys. So did breaking the class rule for a foreign arch and the host's arch by name, added after the first version took `(arch amd64)` on an amd64 host for a foreign one.

**A foreign arch on chroot, since 2026-10-30, rootless.** `(arch arm64)` -- or `arm`, `riscv64`, `ppc64le`, `s390x` -- on chroot runs the tree's programs translated by the host's qemu-user, its kernel the host's, which the plan reports as `arch.ARCH: emulated` with that said. Linux 6.7 gave each user namespace a binfmt_misc of its own; the engine mounts one on the machine's `/proc/sys/fs/binfmt_misc`, where a program looks for it, and registers `/usr/bin/qemu-ARCH` there with the `F` flag before `pivot_root`, so the kernel opens the host's binary at registration and it runs inside a root that has no x86 files. The registration lives as long as that mount, which is the machine's (unmounted, it is gone -- measured), and nothing outside the machine sees it: the host's own binfmt_misc is untouched, so no root and no `qemu-user-binfmt` registration are needed. qemu-user must be static, as Debian's `qemu-user` is; a dynamic one, a missing one, an arch it has no entry for, and a tree with no `/proc` are each refused before the machine starts, naming what is missing. The magic and mask per arch are qemu's own `qemu-binfmt-conf.sh`'s. argv[0] is the program's path, not what its caller passed (no `P` flag, which needs a wrapper). **`hull build` builds for its base's arch:** each step's machine runs as the base's arch, translated on chroot where it is foreign, and each tree is stored as that arch -- where every step's tree was labelled the host's, so a build on an arm64 base ran its steps natively and failed (the case below, run against the build before this, did). **A stored tree carries its arch:** a machine whose source is a stored tree of another arch, pulled with `--arch` or committed with `hull commit --arch`, takes the manifest's arch where it names none, and naming another is refused at plan -- *other/1 is a tree of riscv64, and the machine says (arch amd64)* -- a tree's programs being of the arch they were built for. **Measured** in `test/cli_test.sh`, where `aarch64-linux-gnu-gcc` builds the probe for arm64 (else said not measured): a chroot machine of that tree saying `aarch64` and running its steps, the plan saying `arch.arm64: emulated`, and no `hull-aarch64` in the host's binfmt_misc; and the tree committed as arm64 and run by its ref, naming no arch, saying `aarch64`. In `test/build_test.sh`, a build on an arm64 base whose step says `aarch64`, its result's manifest `(arch arm64)`. In `test/pull_test.sh`, against its registry: an image of riscv64 alone refused by a plain pull, which names the platform there is, fetched by `--arch riscv64`, planned as `arch.riscv64: emulated` with no arch written, and refused under `(arch host)`. **Sabotage** of the tree's arch carried, failing the plan case. In `test/matrix_test.c`, an ns column declaring one foreign arch running it emulated and still refusing another. **Sabotage,** the registration left out, failing the run; the planner's branch left out, failing its case.

### 4.5 The registry: which engine a backend chooses

**`plan/registry.c` holds the loaded engines and makes the choice `(backend …)` asks for**, producing the engine and class that §4.4's matrix takes. It holds pointers to what `hull_engine_register()` returned, up to 32, and allocates nothing.

**Registering checks a declaration once**, so the matrix and everything after it can read one without checking it again. `hull_registry_add()` refuses, each with a reason:

- an engine built for another major ABI;
- a `hull_engine` or `hull_capabilities` shorter than this build's. Minor 1 is the first version, so there is no older struct to read short yet. When the minor moves, this becomes a check per field.
- a missing declaration, operations table or entry table;
- a name that is not a lowercase word, or that is a class's name;
- no class, or a class other than `ns`, `vm` and `emu` (§5.0);
- a name already registered.

**A class chooses the host's default engine of it.** That is the engine host policy names through `hull_registry_set_default()`, which `~/.config/hull/policy.conf` calls, `(policy (default (vm virtualbox) (ns docker)))`, read by every command that plans, since 2026-11-06: a host with no KVM has `(backend vm)` mean VirtualBox with no spec edited. The class stays the spec's and the one line that chooses it, the engine the host's, as §4.12 holds a pool to. A name no engine of the class has, or any other key, stops the command, status 2, a machine on an engine nobody chose being worse than one not run; §7's per-registry signing, when it comes, is a key beside `default`. Until a default is set, it is the first engine registered that implements the class, so registration order is the host's preference.

**An engine named outright runs as the first class it lists**, unless the machine's arch is foreign and the engine implements `emu`, which J.1 says a foreign arch means. "Foreign" is anything but `host` and the registry's own host arch: `(arch amd64)` on an amd64 host is not foreign. A class named outright is not second-guessed: `(backend vm)` with `(arch arm64)` stays vm, and the matrix refuses the arch. With no `backend` written, J.1's `ns` applies. A caller may name the backend instead of the spec, as `hull check --backend a,b,c` (J.8) must.

**Open:**

- **`(qemu (accel tcg))` does not make qemu run as emu.** J.5 says tcg "⇒ emu class semantics", but that is a fact about one engine's tuning key, and the registry knows no engine's keys. Either the declaration says which of its tuning values imply a class, or `(backend emu)` is the only way to ask. For now it is the latter.

**Measured:** `test/registry_test.c` runs 37 cases, and every refusal must carry a reason. In a scratch copy, sabotaging each of thirteen rules failed the suite: the major ABI, the struct sizes, the name rule, the class list, duplicates, the limit, the policy default, first-registered order, foreign means emu, the host's own arch, `ns` when unwritten, an exact name match, and a default that must implement its class.

### 4.6 `hull plan` and `hull check`

**`build/hull` is the first binary**, and it reaches as far as planning: §10's `plan` and `check`, and `engines`.

- **`hull plan`** resolves each machine in a file for the backend the machine names, or for one given with `--backend`. It prints what was rejected, emulated, accepted or ignored, and with `--explain` every field. `--resolved` prints the machine as §4.7's plan wrote it, every default in.
- **`hull check --backend ns,vm,emu`** does the same for every backend listed. It is J.8's CI gate: it exits 1 if any machine is rejected on any of them.
- **Every message names the file, line and column** of the entry that asked, as a compiler's would. A rejection that a token can lift says which token.
- **Exit status:** 0 when nothing is rejected, 1 when something is, 2 when the file cannot be read or checked, or the command is wrong.

**The two engines that ship with the core are declared in `engine/`**, docker and qemu. Each entry comes from what §5 and §6 say of that engine, with a comment naming the section. A field the document does not say an engine honours is left out, and so is rejected:

- **docker** has no `fidelity.odirect` and no media.
- **qemu** offers `fidelity.inotify` only with `--accept vm:inotify-poll`.

Their operations were not written then: every slot was NULL, which was enough for planning and nothing else. Both run machines now (§4.9, §4.11), and each declaration shrank to what its engine does. `hull --version` prints `VERSION` and the copyright line. **`hull-agent --version` names its commit too, since 2026-10-27,** from the same `commit.h`, its object rebuilt when the commit moves: fmake, checking which binaries its run rested on, found hull's commit and no agent's, so a vm's result could name the hull it ran under but not the agent. Only as its one argument, since the kernel hands PID 1 the boot line's leftovers; outside PID 1 it refuses as before.

**The host's arch comes from `uname`**, in the spec's spelling: `x86_64` is `amd64` and `aarch64` is `arm64`.

**Measured:** `test/cli_test.sh` runs 35 cases against `build/hull`, each an exit status and a line of output. Among them, §4's example passes `check --backend ns,vm,emu`, read straight out of this document. In a scratch copy, breaking the exit status, the passing of `--accept` tokens, the loop over backends, the loop over machines and the location of a message each failed it.

### 4.7 The plan: every default written in

**Decided 2026-10-13: the planner resolves defaults, and engines assume none.** The question was open in §4.4. It turned out to be settled already under another name: §2's lifecycle compiles "MachineSpec + chosen backend into an ExecutionPlan" and runs "every spec field" through the matrix, and §3.1 keeps a `spec.resolved.conf` beside each machine.

**`plan/plan.c` writes the resolved machine as readable text**, the form `spec.resolved.conf` takes (§4.1). Writing it is copying:

- Every entry the user wrote is copied byte for byte. Comments between entries are dropped, and those inside an entry stay.
- The planner adds only what was left out: a default inside a record that was written, or a whole entry that was not. Three records are opened up to add to: `security`, each `port` and `volume`, and the `tuning` sections that apply.
- Tuning for another class or engine is copied as it stands, and the matrix reports it ignored.

**The text is then judged as if the user had written it.** It is opened again with `hull_spec_open()`, which holds the planner's own output to Appendix J; a failure there is a bug in hull and is reported as one. It is then resolved by §4.4's matrix, so a default asks of an engine exactly what the same value written would, by the same ids. Every report is moved back to the user's file. A position inside a copied entry maps to its own byte, and an added default maps to the entry it was added for: `(proto tcp)` points at its `(port`, and `(writeback none)` at the machine.

**Defaults written in**, from J or from §4.3's choices:

- `mutable` direct for a dir source, overlay otherwise; `writeback none`, `ssh false`, `on_disconnect stop`.
- `workdir "/"` for every source but a bare image ref, whose manifest supplies one (A.4).
- `hostname` as the machine's name, in a `(machines …)` file.
- `security` with `readonly_root false` and `no_new_privs true`.
- `proto tcp` and `mode rw`.
- The tuning sections that apply, with J.5's defaults.

**Left out, because it is not the plan's to give:**

- `command` and a ref's `workdir`, which are the manifest's; the plan reads no store yet.
- `cpus` and `memory`, which J leaves to the engine.
- `restart`, `env_file` and `backend`, which are hull's own (§4.4).

**`(projection auto)` is §3.9's rule 3.** The plan tries bind, passthrough and block in that order and keeps the first that leaves nothing rejected. If none does, it keeps the first the engine declares, so the report names what is actually wrong. No engine is asked for `auto`, so neither built-in declares it. A projection written by name is kept.

**§3.9's rule 2 is checked here**, since it spans keys and the matrix judges one field at a time. `(mutable direct)` under a block projection is rejected, as `writeback`, unless `(writeback sync-on-stop)` is set.

Open:

- **A fidelity need is not judged per projection.** Rule 3 has the plan pick a projection that satisfies every declared need, but `fidelity.inotify` is one id whatever the projection, so a need never moves `auto`. Fixing that means ids like `fidelity.inotify.passthrough`, or a projection field on an entry. Either changes what engines declare.

**What crosses the ABI is `(plan (class vm) (machine …))` in canonical form** (A.1, `hull_engine.h`): the resolved machine, converted as §4.2 describes, and the class it runs as, which qemu needs because it runs as vm or emu. Two spellings of one machine encode to the same bytes, as A.1 promises: differing in comments, key order, `(projection auto)` and defaults written out.

A.1's "no floats" sits oddly with J.5's `cores_scale`, which takes `1.5`. Canonical atoms carry no type, so it is just the atom `3:1.5`, and nothing breaks. But A.1 was written for the manifest, and a decimal in the plan is a decision J.5 made without saying so.

**Measured:** `test/plan_test.c` runs 23 cases, each stating the whole resolved text or every report with its offset, against made-up engines that force each choice both ways. In a scratch copy, breaking each of twelve rules failed it:

- keeping what a record wrote;
- emu taking vm's tuning;
- copying other engines' tuning untouched;
- direct for a dir source;
- no workdir for a ref;
- the hostname from the name;
- auto trying each projection in turn;
- the writeback rule;
- copied offsets;
- added offsets;
- the size limit;
- moving reports to the user's file.

Two of these had first passed: copying other tuning and copied offsets. Each was caught only after a case was added for it, one with a section missing a key and one with an offset inside a copied entry, not at its start.

### 4.8 The reference engine, and `hull run`

**`engine/chroot.c` is the first engine that runs a machine**: §5.0's "chroot — near-trivial, useful as the reference plugin implementation", done rootless, class `ns`, registered after docker, so `(backend ns)` picks docker and `(backend chroot)` asks for it. An image ref not in the store is refused: `hull pull` it first.

**The machine**
- **Namespaces:** new user, mount, UTS and PID, the user mapped to root. The dir is bound onto itself, read-only for `(readonly_root true)`; the remount keeps the flags the user namespace locks, read by `statvfs`. Nothing is created in the user's dir; `/proc` is mounted where the dir has one.
- **Root by `pivot_root`, since 2026-10-22,** the old root detached and `/proc` mounted before it goes, so `unshare -rn` works inside. Rejected: `chroot(2)`, which forbids a nested user namespace. A machine of the host's `/` still cannot nest one.
- **`/dev`, since 2026-10-23,** where the dir has one: a tmpfs with the host's `null`, `zero`, `full`, `random`, `urandom`, `tty` bound in, links to `/proc/self/fd`, its own `pts`, and `shm`. The host's `/` keeps the host's.
- **Then** `workdir`, `hostname`, `no_new_privs`, and `command` exec'd with only `env`'s environment.
- **`command` is searched for as docker does, since 2026-10-21:** a slash runs as given; else each directory of the machine's `PATH`, or docker's default `/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin`, inside the root; a file that will not run is passed over, EACCES if none will, else ENOENT. `hull_access_execute()` in `engine/access.c`, shared by `hull exec` and the qemu agent. **That default is the workload's `PATH` too, since 2026-10-22,** where neither spec nor image names one.

**PID 1 is a small init; the workload is PID 2.** Rejected: the workload as PID 1, which ignores unhandled signals and would have to reap orphans. The init sets up, forks the workload, forwards TERM, INT, HUP, QUIT, USR1, USR2, reaps orphans and reports the wait status. A KILL to it ends the namespace whole (§5.2's agent in miniature). A signal just before its wait is forwarded a wakeup late.
- **The workload leads its own session,** so only `stop`, not a signal to hull's process group, ends it.
- **Output:** a thread per machine reads stdout and stderr into `on_data` (rule 3), then reports `on_exit`. `stop` is TERM, then KILL after its timeout.

**`(init PATH)`, since 2026-10-29:** the image's init as PID 1 (as §4.11). PID 1 execs the image's init; hull's init goes on as its child `hull-init`, starting the workload once that exec has happened. When the workload ends it runs `/sbin/poweroff`, waits 20 s, then `reboot()`. A stop's TERM goes to `hull-init`, its KILL to PID 1. A missing init: *the machine has no init it can run*. Kept and adopted, since 2026-11-02, a stop still reaches the workload through `hull-init`.
- **systemd as PID 1, since 2026-11-12, the holder's word that day:** the machine gets a cgroup and a cgroup namespace rooted at it -- `hull-PID` under the core's cgroup where delegated, else a `Delegate=true` scope, else none (sysvinit, OpenRC need none). The image's init gets `container=hull`. The cgroups go with the machine, a kept one's path in its state (`cgroup PATH`).

**`cpus` and `memory`, since 2026-10-29, at the holder's asking,** a ceiling as §6 has them for ns: the init is moved, before its workload starts, into a systemd scope `hull-PID.scope` with `CPUQuotaPerSecUSec` and `MemoryMax` via `busctl` `StartTransientUnit`.
- Why systemd first: cgroup v2 lets only an empty cgroup enable child controllers, and the core shares its shell's.
- **With no manager, the user's own cgroup, since 2026-12-11** (`own_limits`): `cpu.max` and `memory.max` of a `hull-PID` below the core's cgroup, where that is delegated -- pam_cgfs, a service's init script, a CI runner. What is in it, the core and its shell, waits in `hull-rest` beside the machines, and is put back, the controllers off, when the last machine has gone. Chosen over refusing, which is what a delegated cgroup got while `hull doctor` called it ok.
- Neither is refused, not run unlimited. `hull doctor` said such a machine goes *unenforced*; it is refused, and doctor says so now.
- Enforcement measured in `make check-systemd`, in a vm whose root delegates a cgroup: 200 MB under `64M` stopped, two 3 s loops under `(cpus 1)` 3 s of CPU and 6 without it.

**Network**

| Key | chroot | docker | qemu |
|---|---|---|---|
| none, or `(network nat)` (since 2026-10-27, the holder's choice) | own namespace, pasta NAT | its bridge | passt |
| `(network none)` (since 2026-10-22, the holder's choice of a machine key over a build-only path) | own namespace, `lo` up | `none` | no NIC, `lo` only |
| `(network host)` | the host's | `host` | rejected |
| `(network bridge)` (since 2026-10-27, the holder's choice) | veth on a host bridge | `bridge`, or the docker network `(bridge NAME)` | tap on the bridge |

Under `(network host)` and an overlay the machine's `/etc/resolv.conf` is the host's, as docker's is (2026-12-11): an image's own names another network's resolver, and most have none. Other values are refused. `hull exec` joins its network namespace. A spec wanting the host's network says `(network host)`.
- **NAT:** the core runs pasta as the user, attached to the init by pid once its uids are mapped: `--config-net`, `eth0` `10.0.2.15/24`, gateway `10.0.2.2`, resolver `10.0.2.3` bound read-only over `/etc/resolv.conf` (as `/etc/hosts` is, Appendix D), `--no-map-gw`, IPv4 only -- passt's terms, one network on chroot and vm. Since 2026-10-31 the engine ends pasta with the machine, freeing its ports.
- **Ports** are forwarded by pasta from the machine's §8.1 `127.107` address (`-t` or `-u` `ADDRESS/HOST:GUEST`), with no forwarder of the core's; refused with `host` or `none`. `(ssh true)` binds sshd at `0.0.0.0:2222` inside.
- **Segments** beside NAT or a bridge take `eth1` on, `eth0` being the network's; since 2026-10-29 the resolver is hull's `.1` (Appendix D). Refused beside `(network host)`.
- **Bridge needs root:** a core run as root, or since 2026-11-01 root mode, hull-root placing the veth (§7); else refused, *(network bridge) needs root: …*. Whether root mode takes the plain gate over is open.
- **`hull0`,** where no `(bridge NAME)` is given, made on first use and left, as docker0: `172.31.0.1/15` gateway, `ip_forward` on, nft table `ip hull` masquerading `172.30.0.0/15`. A machine is `172.30.x.y/15` for its `127.107.x.y`, unique among live machines. Its resolver is the host's non-loopback one, or else a **DNS relay** in the core at `172.31.0.1:53`, UDP and TCP passed unparsed to the host's. A kept machine loses names with its core.
- **`(bridge NAME)`:** `eth0` on that bridge, addressing the workload's own; a name that is no interface is refused, and so are ports and `(ssh true)`, hull knowing no address to splice to.
- **How:** `ip` and `nft`, in `engine/hostnet.c`, shared with qemu's tap `hvX.Y` (§4.11); the veth goes with the namespace.
- **Ports on `hull0`** via pasta without `--config-net`, `--address` the machine's bridge address.
- The spec's key mask is a `uint64_t`, `MAX_KEYS` 64 (33 keys with `bridge`).

**Overlay:** a dir source as an overlay is overlayfs in the machine's mount namespace, upper a tmpfs; declared emulated. The dir, cloned by `open_tree()`, is `lower/` in a tmpfs over its own path, mounted at `merged/` with relative paths and `userxattr` (without it, removing a lower directory fails EIO). `/` keeps the dir's mode. A read-only root is bound, not layered.
- **Limit:** changing a file whose owner or group is unmapped fails EOVERFLOW. Mapping more needs setuid `newuidmap`/`newgidmap`; §7 both wants subordinate uids and forbids setuid helpers. **Which gives way is the holder's**; until then one uid and one gid.

**Volumes:** `open_tree()` before the root changes, `mount_setattr()` for `(mode ro)`, `move_mount()` after, so the guest path resolves inside. Rejected: a plain bind at rootfs-plus-path, which follows a rootfs symlink on the host. The guest path must exist, as the declaration says; a host path is relative to the file.

**`hull run [-f FILE] [--backend B] [--accept TOKEN]... [NAME]`** plans the file's machine, or NAME's in a `(machines …)` file, runs it through the core (§4.10), and turns SIGINT/SIGTERM into `stop`.
- **Paths are the file's:** the plan carries `(plan (base "/dir") …)`, resolved through `engine/access.c`, so nothing depends on where the core started.
- Plan reports go to stderr. **Exit status as docker's:** the workload's, 128 + signal, or 125 when hull could not plan or start it. An engine without operations says so, 125.
- **No NAME runs every machine, since 2026-10-23,** Appendix D's whole file: all planned first (one refused starts none, 125), run over one connection, output a line at a time behind padded names (`alpha | …`). The first to end non-zero sets the status and the rest are stopped; else 0 once all end.
- **`(ends_run true)`, since 2026-12-11:** a test's client beside servers that serve for ever. The run ends once every machine that says it has ended, the last of them where several do, and stops the rest, whose status then is not the run's. A failure still ends it at once. Decided from the aims (testing networks of machines); docker compose has it as `--abort-on-container-exit`, a flag of the run, where hull's is the file's, as `after` and `ready` are.
- **`(after NAME …)` and `(ready …)`, since 2026-10-31, on the holder's word:** a machine starts once those it names are up. Up means started, or with `(ready (command …) (interval "1s") (timeout "5m"))` its command exits 0 in it, or with `(ready (port N))` a `dial` to that port is taken -- one or the other. A timeout (from start) or an end before ready stops the run, 125. The spec refuses self, unknown and cyclic `after`, and both keys on a lone machine. A command too, as a listening port is less than ready. On an impaired segment start order moves which frames meet loss; vary `(seed N)` first.

~~**Open:** chroot is not in Phase 1's flip~~ -- it is, since 2026-10-31: `make check-flip` runs the same file on chroot, vm and emu with Docker absent, then docker (`test/flip_test.sh`, Phase 4's exit).

The section as it stood on 2026-12-01 -- the measurements, the faults that shaped it and the reasoning in full -- is in `doc/journal.md`, *§4.8 as it stood, 2026-12-01*.

**What a program finds, alike on every engine, since 2026-12-11.** One image, `debian:trixie-slim`, asked the same questions on docker, chroot, vm and emu, its answers compared: docker gave what the others did not, and images are written for docker. Settled toward docker's:

| What | Was, on chroot and vm | Is |
|---|---|---|
| `/etc/resolv.conf` where the image has none | vm: none, so no name resolved; chroot's `(network host)` the same | made (§4.11) |
| A volume that is a file | chroot: `Invalid argument`; vm: an I/O error in the guest | as docker's; on a vm shared in a directory of its own, `hull.files=` telling the agent. VirtualBox refuses it |
| `HOME` | unset but under `(user …)` | the user's, root's where none is named |
| The machine's own name | no address, which a JVM, Erlang and sudo ask for | in `/etc/hosts`, `10.0.2.15` under NAT, else `127.0.1.1`, the file the machine's to write; not in a build step or a tree used in place |
| umask, chroot | the caller's, so a build's modes were too | 022 |
| Ports below 1024 and ping for a user not root | refused | allowed, in a network of the machine's own |
| `/sys`, chroot | empty | sysfs, read-only, with a network of its own |

Left apart, each said elsewhere: the uid and capabilities (docker's is the caller's, §4.9), seccomp (docker's alone), `/sys` writable and the whole `/dev` on a vm, whose kernel is its own, and its 1024 open files where the host's limit passes into the other two.

### 4.9 The docker adapter

**`engine/docker.c` drives the Docker daemon through its API**, as §5.0 says: HTTP/1.1 over the daemon's unix socket (`$DOCKER_HOST` when it names one), API `v1.41`, one connection per request.

- **A machine is one container.** It is created from the plan, then attached to before it starts, so nothing it writes is lost, then started.
- **Output** arrives on the attach stream in docker's multiplexed frames and goes to the core through `on_data`. When the stream ends, the reader asks `/wait` for the exit status.
- **`stop`** is the daemon's stop: SIGTERM, then SIGKILL after the timeout. `destroy` removes the container by force.
- **Every container is named `hull-<hostname>-<pid>-<n>` and labelled `hull.machine`,** so one left behind by a hull that was killed can be found and removed by name. That is `running-code.md`'s point about a container: it belongs to the daemon, and a killed client cannot clean it up.

**The workload runs as the invoking user's uid and gid**, by §7's rule. Under a rootful daemon the container's root is host root, so the adapter does not use it.

- **Volumes:** what a workload writes through one is the user's own file, and the test checks it.
- **Capabilities:** docker gives them only to a root workload, so `(allow …)` is declared rejected on docker with that reason. Granting them by running as root would be the end of the line, reached by default.

**What the create request carries:**

- **The basics:** the image ref, `Cmd`, `WorkingDir`, `Hostname` and `Env`.
- **Volumes:** `Binds`, with host paths made absolute, since the daemon resolves nothing relative. `hull run` stands in the file's directory.
- **Ports:** `PortBindings` on the machine's address (§4.10), tcp or udp as the plan says.
- **A udp port on docker is not quite qemu's,** measured 2026-10-20 on docker 26.1.5, where the daemon runs no userland proxy and the kernel's NAT carries the datagrams. It drops an empty datagram, which hull's qemu forwarder delivers. And a datagram refused in the container, sent while nothing listens, moves the client to a new port there: the probe saw 59316, then 58599 once it listened again, where qemu's flow keeps the client's port (§4.11). Both are docker's, not hull's: hull only asks for the binding. A server that keys state on the client's address loses it on docker, and not on qemu.
- **Limits:** `NanoCpus` and `Memory`.
- **Security:** `ReadonlyRootfs`, `no-new-privileges` and `CapDrop ALL`.
- **`Init`, docker's own tini, as PID 1,** for the same reason §4.8's chroot engine has an init: a workload at PID 1 ignores `stop`'s SIGTERM, and nothing reaps. A command that is not there is therefore the init failing to exec it, status 127, as a shell would report it, not a failed start.

**A dir source runs as an overlay, from §5.0's "cached docker import of the tree".** In place it stays rejected: docker cannot run a directory as it stands.
- **The image is named for the tree:** `hull-dir:<SHA-256 of its tar>`. The daemon is asked for it first, so an unchanged tree is imported once. A second run of the test's tree took 0.6 s.
- **The tar is the same bytes for the same tree** (`engine/tree.c`): ustar, with a pax header for what does not fit, entries in bytewise order, and only the mode, owner and mtime on disk. Every entry is opened from its directory's descriptor, so no symlink is followed. A hardlink is written as a file of its own, a socket is left out, and a device node is refused, since the root daemon would make the node.
- **Read twice, tagged once.** The first reading gives the digest. The second streams into an untagged import while it is hashed again, and the image is tagged only if the two digests agree, so a tree that changed between the readings never wears a name it does not hold. Otherwise the image is deleted and the run refused.
- **Its cost:** the files keep the user's owner, so the user writes where they own, and writes land in the container, as an overlay's do. `/` itself is root's, as docker makes every image's, and the declaration says so. A `./` entry for the root was tried, and docker ignores it.
- **`engine/sha256.c`** is FIPS 180-4's SHA-256, which the store will want as well (§3.5). `test/sha256_test.c` holds it to FIPS's examples, the three lengths where the padding does or does not take a block of its own, and one input fed in pieces of every size.
- **`test/tree_test.sh`** reads the tar back with Python's `tarfile` and GNU tar, neither sharing its code: every entry's kind, mode, owner, mtime, link and content, long names and a long link through pax, bytewise order, the same bytes twice and for the same tree made in the other order, a changed byte changing them, and an unreadable file named.

**The declaration shrank to what the adapter does.** `ssh` and `secrets` left it, because nothing provisioned sshd or materialised a secret. `secrets` came back on 2026-10-21, once they were materialised (§4.10). One consequence: §4's example, which has `(ssh true)`, is refused on ns for that one field. Declaring `ssh` would run the machine without sshd and without a word, which §6's rule 1 forbids.

**The image's init as PID 1 on docker, `(init PATH)`, since 2026-11-23, the holder's asking that day -- and without root.** Refused from 2026-10-31 because the workload runs as the user, so an image's init would be PID 1 as the user, and a rootful daemon's container root is the host's, which root mode would never be offered for (§7). The user's way round is chroot's (§4.8): a user namespace in which the user is root, made inside the user's own container. The container's entrypoint is `hull-agent init PATH -- COMMAND` (`agent/agent.c`), the agent bound in read-only as on segments, after `wait-nics` where there are segments:
- **As the user, it unshares a user and a PID namespace,** maps 0 to its own uid and gid, and forks the namespace's PID 1, which unshares a mount namespace of its own, mounts the namespace's `/proc`, and hands over as chroot's init does: PID 1 execs the image's init with `container=hull` and nothing of hull's open, its child goes on as `hull-init`, a subreaper, once the exec has closed a close-on-exec pipe, and runs the command. When the command ends, hull-init writes its code to a pipe, asks for `/sbin/poweroff`, and ends the namespace by `reboot()` after the 20 s grace. The process outside ends with that code.
- **A stop's signal** reaches docker's tini, then the agent outside, which passes it to `hull-init` found by name among PID 1's children, and so to the workload, as on chroot. PID 1's mount namespace is its own for this reason: the first build shared one with the agent outside, so mounting the namespace's `/proc` hid the container's from it, the agent never found hull-init, and a stop waited out its timeout for the KILL.
- **`hull exec`** runs `hull-agent enter -- COMMAND`, which finds the namespace's PID 1 as the one process whose `NSpid` ends in 1 one level down, enters its user, mount and PID namespaces, and runs the command in a child, so an exec sees the machine the workload sees.
- **What the container is given for it, and why that is not root:** docker's seccomp profile refuses a user namespace without `CAP_SYS_ADMIN`, its AppArmor profile's mount rules would deny the mounts inside, and the kernel mounts a PID namespace's own `/proc` only where no mount hides part of the one there, which docker's masked and read-only `/proc` paths do. So the container runs `seccomp=unconfined` and `apparmor=unconfined`, with `MaskedPaths` and `ReadonlyPaths` empty but for a read-only stack's. What those confine is the user's uid with no capabilities in the daemon's namespace, held to the kernel's own rules for any user's process -- what it could do on the host as itself, as on chroot. Measured first by hand: under docker's profiles `unshare -Ur` fails, *Operation not permitted*; without them, mounting a tmpfs and the PID namespace's `/proc` succeed, the capabilities full in the namespace and none outside.
- **Its declaration is emulated,** naming the namespace, the profiles not applied, and the network: docker's, which the namespace's root cannot configure, as its netns is the daemon's. `(user …)` beside it is refused as on chroot, and `(ssh true)` beside it too, since dropbear's sessions start as the container's root outside the init's namespaces, where the machine's processes are not -- a refusal `make check-docker` cannot reach, its runtime directory not being a tmpfs, so ssh is refused before the engine is asked.
- **Which inits, measured by hand 2026-11-23** on images `hull build` made: alpine's busybox init, OpenRC's (`apk add openrc`, `/run/openrc` made by its sysinit) and Debian trixie's sysvinit (`sysvinit-core`, `init [2]` with its six gettys) run as PID 1, and each ends with the workload's code; sysvinit's own shutdown outlasts the grace and is ended after it, as chroot's would be. **systemd does not run here,** exiting at once with *Failed to create /init.scope control group: Read-only file system*: a rootful daemon makes the container's cgroup for root, and nothing gives the user one, which is chroot's condition without a delegated cgroup. The agent then says *the machine's init ended, status 255, before its workload did*, 125. systemd wants chroot with a delegated cgroup, or a vm.
- **Measured** in `make check-docker`, alpine's busybox init: PID 1's command line `/sbin/init`, the workload's pid not 1 and its uid 0, its code 3 the machine's, ending inside 15 s by the image's poweroff; an exec seeing the same PID 1 and one `hull-init`; a stop reaching a trapping workload inside 7 s of an 8-second timeout; an init not there refused, 125; one that ends under its workload said, 125; `(user …)` beside it refused. **Sabotage,** in a scratch worktree, each failing named cases of the 133: the workload run with no hand-over, four (PID 1, the exec, the missing init and the ending init); the signal not passed to hull-init, the stop; the exec not entering the namespaces, the exec; no poweroff asked, the end inside 15 s, and the stop, the machine then outliving its workload by the grace.

Open:

- **An image that needs root inside**, an `apt-get` in a build step say, fails on docker as the user. It wants an engine that maps root to the user, as chroot and the native ns engine do, not docker's root.
- **A named image must already be the daemon's.** This engine asks it to pull nothing; `hull pull` is the OCI border's, into hull's own store (§3.5).
- **Sabotage,** baseline first, in scratch copies. Breaking each of these failed a named case: the tar's sorting, its pax names, its checksum, its mode and its mtime; a SHA-256 round constant and its padding boundary; the daemon's cache being asked, and the tag's name. Breaking the tag left images under the wrong names, removed afterwards by the ids docker's event log gave for imports in that window.
- **Phase 1's exit is met, and `make check-flip` holds it (§12).** The file has to say `(mutable overlay)`, since docker refuses the in-place default. chroot runs an overlay too (§4.8), but it is not one of the three: it refuses the file's port.
- **One import per tree is kept, not one per state of it.** Each import is labelled `hull.tree`, the SHA-256 of the tree's real path, so two spellings of a path or a link to it are one tree, and no path can break the label instruction or the query. A fresh import removes the tree's others, unforced, so the daemon keeps one a container uses or one with another name too. Each is labelled `hull.path` as well, the real path in hex, so that gc can ask whether the tree is still there.
- **`hull gc` removes an import nothing wants, unforced,** added 2026-10-20: one whose tree is no longer a directory, and one with no `hull.tree` or `hull.path` label, being older than the labels. The daemon keeps one a container uses, and gc reports it kept with the daemon's reason, then removes it once the container has gone. A live tree's import is left alone. It is the engine's `gc` op, appended to `hull_engine.h`'s ops under rule 4. The core asks each engine that has one, on a thread of its own, since a daemon's answers may take a while, and the answers reach only the frontend that asked: each client's place carries a generation, as a machine's slot does. §3.4's store has a `hull gc` of its own to come, by reachability, and that will join this one.
  - **Sabotage,** baseline first: breaking each of these failed a named case: taking an unlabelled import as wanted, never finding a tree gone, not writing `hull.path`, and the core never saying `done`, which leaves `hull gc` waiting until its `timeout`. Not tested: forcing the removal, which the daemon refuses for a running container anyway (above), and the client's generation, which no case can make reach a second client.
  - **Sabotage:** breaking each of these failed a named case: retiring at all, the label, keeping the fresh import, and the real path. Removing with `force=true` first passed. The daemon refuses even a forced removal of an image a running container uses, so that case could not tell. An image with a second name is what force would take, and the case for it fails.
- **Untested:** a tree that changes between the two readings, which a test cannot time on purpose.

**`make check-docker`**, not part of `make check`, runs `test/docker_test.sh` against the daemon the account can reach. It uses `alpine:latest` and does not pull it. There are 133 cases, counted 2026-11-23; among them:

- output on its own stream, the exit status, env, workdir, hostname and the user's uid;
- volumes, a write through one that lands as the user's file, and a read-only root;
- no capabilities, and a grant refused;
- a signal from the workload, and SIGTERM to `hull run` stopping the machine inside docker's ten seconds;
- a port reached from the host on the machine's address, and not on 127.0.0.1; and a udp port, to the probe's echo, each of two clients answered on its own and datagrams of 1, 1400 and 65,000 bytes whole;
- `hull ssh`, alpine's login shell on a terminal with the frontend's TERM;
- a dir source as an overlay: imported under the digest the test works out with `sha256sum`, run as the user, writing into the container and not the directory, imported once for two runs and again once changed, labelled with its tree's path, an older import kept while a machine uses it and retired once nothing does, and one with a second name kept; in place, refused;
- `hull stats`: the probe's CPU, memory and synced writes, an ended exec's CPU and writes added, and an ended container refused;
- `hull proxy-ssh` reaching the container's undeclared port 22 both ways, and refused while nothing listens;
- `hull gc`: an import whose tree was deleted removed, one made by docker with no label removed, one a running machine uses kept with the daemon's reason and removed once it has stopped, and a live tree's left alone, each checked against what the daemon then holds;
- a kept machine under a core killed outright: its file written, taken back by the core `hull ps` starts, its log from before and after, an exec, its exit through `attach`, and its file and container gone after; one whose container went meanwhile forgotten, one that is not hull's not taken, and one stopped no longer kept;
- a missing image and a missing command;
- `(init …)`: alpine's busybox init as PID 1 of the agent's user namespace, an exec into it, a stop through it, and its refusals (above);
- no `hull-dtest-` container left at the end.

In a scratch copy, breaking each of these failed it:

- the init;
- dropping capabilities;
- running as the user, which also made the write through a volume fail;
- keeping stderr apart;
- the read-only root;
- the read-only volume;
- the port bindings, and, on 2026-10-20, binding every port as tcp;
- the environment;
- the workdir;
- the exit status;
- removing the container, which left 15 behind, and the harness removed them by name.

The read-only volume had first passed: while the container ran as root, a write into a read-write volume was refused as well, for want of a capability. A test asking only whether the write was refused could not tell the two apart, so both read-only cases now require "Read-only file system" by name.

`make check` itself needs no daemon. Its case for an engine with no operations moved from docker to qemu, and went once qemu ran machines (§4.11).

### 4.10 The core: one per user, local first

**Decided 2026-10-15, by the holder: build the per-user core now, on a local socket, with a protocol of hull's own.** §2's shared encrypted protocol is unsettled; moving onto it later changes how frontends reach the core, not what it does.

**Where it lives**

- **Socket:** `$XDG_RUNTIME_DIR/hull/core.sock`, 0600 in a 0700 directory -- §7's "user-owned socket". Where the path exceeds a socket address's 108 bytes, both sides name it as `/proc/self/fd/N/core.sock` through a descriptor on the directory.
- **No `XDG_RUNTIME_DIR` (or empty), since 2026-10-22** (`cli/runtime.c`): the frontend picks one and sets it for the core and engines: `/run/user/UID` if present (never made here); else `/dev/shm/hull-UID` where `/dev/shm` is tmpfs or ramfs, secrets needing memory (Appendix C); else `/tmp/hull-UID`, where secrets are refused. A found directory is taken only if, opened without following a symlink, it is the user's and 0700; else the next is tried. The NSS module (§8) looks in the same order and makes nothing.

**The protocol**

Described in situ, `core/frontend.situ`, beside Appendix B's, with the same framing (`agent/message.situ`: big-endian u32 length, one canonical s-expression of at most 1 MiB).

- Entries are in canonical order. Every message carries `(ch n)`, left out in the table. Channel 0 is control; the frontend allocates the rest, one per request, and the core answers on it.
- `make test` holds the schema to `core/frontend.vectors` and `core/frontend.refused.vectors`.

| Frontend → core | Core → frontend | Purpose |
|---|---|---|
| `(hello (proto n))` | `(hello (core_version v) (proto n))` | version and build (below) |
| `(run (machine id) (plan …))` | `(started (machine id))`, then `data` and `exited` | run a machine from a plan the frontend made (§4.7) |
| `(attach (machine id))` | `data`, `exited` | a running machine's output from now on |
| `(logs (follow true\|false) (machine id))` | `data` …, then `eof` unless following | what it has written, kept by the core |
| `(stop (machine id) (timeout_ms n))` | `(done)` | SIGTERM, then SIGKILL |
| `(kill (machine id) (signal HUP\|INT\|QUIT\|TERM\|USR1\|USR2\|KILL))` | `(done)` | a signal for its workload |
| `(pause (machine id))`, `(unpause …)` | `(done)` | stop or resume every process |
| `(stats (machine id))`, optional `(guest true)` | `(stats (cpu n) (io n) (memory n))` | what a running machine costs |
| `(list)` | `(machines (machine (address) (class) (engine) (id) (state))…)` | what the core holds |
| `(dial (machine id) (port n))` | `started`, then `data`, `credit` and `exited`, as for `exec` | a connection to one of the machine's ports, declared or not (§8.1) |
| `(gc)` | `data` …, then `(done)` | what engines keep that nothing wants, reclaimed |
| `(exec (argv w…) (machine id) (tty false\|((cols n) (rows n))))` | `started`, then `data` and `exited` | a command in a running machine |
| `(data (buf b) (fd 0))`, `(eof)`, `(credit (bytes n))`, `(winch (cols n) (rows n))`, `(signal (signal …))` | `(credit (bytes n))` | an exec's stdin, credit both ways, resize, signal |
| | `(lost (bytes n))` | output a follower fell too far behind to read |
| | `(data (buf b) (fd 1\|2))`, `(exited (code n) (signal n))`, `(eof)`, `(error (reason r))` | as B.3's |

- **Left to the core, not the schema:** channel not 0 and not in use, machine id a DNS label, terminal 1..65535 each way, signal one it forwards, the elements of a run.
- **Every message read is validated** by situ-generated C for its direction before anything reads it (`core/wire.c`); it compiles as situ writes it since situ `b186326`.

**`hull core`: `core/core.c`**

- **One thread** owns the machine table and polls socket, clients and a wake pipe; engines report through a queue, so the table has one writer.
- **Each machine's events carry its generation**, so a late one cannot land on a later machine in the slot.
- **A stop runs on its own thread**; since 2026-11-13 a machine's end waits for its stop threads before `destroy`.
- **Keeps** the newest 1 MiB of each machine's output, and every machine run (`exited` once it has) until the slot is reused or the core goes.
- **One core per user:** `flock` on `core.lock`, which holds its pid. A second core finding lock and socket gives way, exit 0.
- **Idle exit:** after `HULL_CORE_IDLE` seconds (30) with no client and no running machine, counted on the monotonic clock from the end of the last busy wait. SIGINT/SIGTERM stop its machines first -- kept ones too; adoption covers a core killed, not one asked to leave.
- **Going:** unlink socket and close listener first, release the lock last, so a frontend arriving starts a core that waits up to a minute for the lock.
- **Checks its place about once a second, since 2026-10-29** (`check_place`): its socket removed while it still holds the lock file, it binds again; its lock file replaced or socket path naming another, it says so in core.log, once, with its pid.
- **`core.log`** is truncated only by a core holding the lock, and logs each core's pid.
- **Nothing waits on a frontend.** Sockets are non-blocking with a queue each drained by `poll()`; a frontend leaving 8 MiB unread is dropped.

**Build skew.**
- Since 2026-10-25 the hello carries the commit (`HULL_COMMIT`, which `--version` prints; `HULL_VERSION` is `0.1` for all builds), and the frontend warns when the core's differs. Both `unknown`: not compared.
- **An idle core gives way, since 2026-10-31.** The frontend's hello also carries its commit and executable identity (`hull_wire_exe()`); by `hull_wire_same_build()`, one commit is one build unless `-dirty` or `unknown`, when executables decide. A core of another build holding no machine and no other frontend answers `(replaced true)` and goes; the frontend starts its own build's core. Otherwise it stays and the frontend warns -- decided in the core, under the lock, so two frontends cannot take a core from each other.

**Output to followers.** `run`, `attach` and `logs` are followers, each holding its place in the log, fed only while under 64 KiB of its frontend's queue waits.
- A follower that falls behind holds back neither core nor machine; it loses what leaves the log and is told in a `lost`. It hears `exited` once it has read to the end. Reason: one `attach` in a stopped terminal must not stop a machine for everyone.
- **Except the run that started the machine, decided by the holder 2026-10-29:** it behaves as a pipe. `on_data` waits while that run's follower is `RUN_WINDOW` (256 KiB, under the log's MiB) behind, so the workload blocks writing. Let go when that follower is done or its client goes, when the machine is stopped, and when the core goes. A vm's output rides the agent connection's credit (§4.11).
- Rejected: losing all but the log's last MiB to a slow `hull run m | slow`, against §1's "a machine's output is `hull run`'s".

**The frontend**

Starts the core when none answers, double-forked, in its own session. `hull run` plans here and runs through the core. `ps`, `stop [--timeout S]`, `logs [-f]`, `attach`, `exec`, `kill`, `stats` start no core -- except when `hull/machines/` holds a kept file --.

- **A machine's id:** its name in `(machines …)`, else `hostname`, else the file's directory name, lowercased to a DNS label. Two running machines cannot share one.
- **SIGINT/SIGTERM to `hull run` stops the machine.** A hangup or the frontend killed is a disconnect: `(on_disconnect stop)` (default) or `keep`.

**Kept machines outlive a dead core**, and the next takes them back: §5.0's `adopt()` and `persist()`, on every built-in engine.
- Once a kept machine starts the core writes `hull/machines/ID` by rename: `(4:kept (7:machine ID) (6:engine …) (5:class …) (5:state S))`, S the engine's `persist()`; removed at exit.
- A starting core reads them all under the lock before serving, and `adopt()`s each. A file that is bad, or that the engine cannot adopt or says is gone, is forgotten; one it cannot reach now (daemon down) is left; `core.log` says which.
- **docker** persists the container id; adoption requires a `hull-…` name and follows logs from the start.
- **qemu** is in §4.11.
- **chroot:** the init relays the workload's output and status over a socket pair. Under keep it has no parent-death signal, binds `init.sock` in its own 0700 `hull/chroot-PID-N`, and holds the last 256 KiB while no core reads. `persist()` gives init pid, directory and plan; adopt requires the socket peer's pid to match. Unkept, it dies with its core.

**Secrets, J.3's, since 2026-10-21, on docker, chroot and qemu.**
- **The frontend resolves them**, as the user on the user's terminal: `file:PATH`; `exec:COMMAND`, stdout of `/bin/sh -c` in the spec's directory; `age:PATH`, `age --decrypt` with `-i $HULL_AGE_IDENTITY` when set. At most 64 KiB; a failure refuses the run, 125, before anything runs.
- **Decided here, not by J.3:** `exec:` is a shell command line, and the `$HULL_AGE_IDENTITY` name. `age:` is tried only as far as its absence.
- **The holder's call, open:** whether `exec:` wants a confirmation -- a cloned project's file runs a host command at `hull run`, as a Makefile does at `make`.
- **Wire:** the run carries `(secrets (NAME VALUE) …)`; the core takes exactly the plan's names, each once.
- **The core writes them** 0400 into `hull/secrets/ID` and gives the engine `(secrets DIR)`; a plan bringing its own is refused. A runtime directory not tmpfs/ramfs refuses the run. Removed at exit or failed start; a starting core removes any of a machine it does not hold.
- Seen at `/run/hull/secrets`, read-only: docker binds it; chroot mounts a tmpfs on the dir's `/run` (which must exist) and the directory nosuid, nodev, noexec under it; qemu sends them in the agent's `spec` (`agent/protocol.situ`), zeroing its copies, and the agent mounts the same.
- **`(expose env)`** puts `NAME=VALUE` in the environment; the frontend warns, and docker's `inspect` shows it.

**Tests never touch the account's core:** each sets `XDG_RUNTIME_DIR` under `BUILD_DIR`, with `HULL_CORE_IDLE=1`.

**`hull exec [-t] ID [--] CMD [ARG…]`**

- Sends `exec`, then stdin as `data (fd 0)` and `eof`; exits with the command's status. Before `started` an `error` is the exec refused (125); after, it refuses a resize or signal and the command runs on.
- A frontend that goes takes its commands. A machine that exits takes its commands, and their frontends are told how each ended (137 for SIGKILL).
- **stdin on credit (B.2):** 65536 bytes with `started`, returned as bytes reach the command, over-sending refused; written by a thread per exec from a 64 KiB ring. `stream_eof` from another thread ends a write (`hull_engine.h`).
- **Output on credit:** 64 KiB unasked; `hull exec` returns credit per batch written out; over-credit refused. The engine's reader waits in `on_data` while 64 KiB is uncredited, so the command blocks writing (`on_data` may wait: call it holding nothing `stream_eof` or `stream_close` need).
- **chroot:** a forked helper joins the init's namespaces via `/proc/<init>/ns/*` and root via `/proc/<init>/root`, and forks the command with the machine's env, workdir, `no_new_privs`, own session and `PR_SET_PDEATHSIG`. Helper and init close every inherited descriptor they do not need. A pid is signalled only while unreaped.
- **docker:** the exec API, as the user, on a hijacked connection; ending and signalling go to its host pid.

**With `-t`:** the command gets its own pty as stdin, stdout, stderr and controlling terminal; the frontend's terminal is raw meanwhile and restored however it ends. `-t` refuses a non-terminal stdin.
- **Size in the request,** `(tty (cols n) (rows n))`. Rejected: B.3's `(tty true)` then `winch`, since a command reading its size at once saw 80x24. SIGWINCH sends `winch`.
- **HUP, INT, QUIT, TERM, USR1, USR2 to `hull exec` are forwarded** as `signal`, blocked except inside `ppoll()`; the command decides. SIGKILL is a disconnect.
- **An `eof` on a terminal ends nothing:** it closes a second copy of the master.
- **chroot:** the host's pty, passed in open, `TIOCSCTTY` after `setsid()`; signals go via the helper, the only process signalling the command's pid. **docker:** `Tty`, resized once started (API 1.41 cannot size at create), so a command may see the daemon's default first.

**`hull kill [-s SIGNAL] ID`**

KILL by default; `-s` takes `TERM`, `SIGTERM` or `term`, the same seven names.
- `kill`, not `signal` on a channel: a frontend's channels are its requests, and a machine is not one.
- `done` means sent. Each engine signals the machine's init, which forwards it; KILL ends the machine, 137.
- An exited machine is refused by the core.

**`hull stats [--guest] [--over S] ID`**

From the host, as the engine measures: CPU microseconds (user+system), storage bytes (`read_bytes`, `write_bytes`), memory by Pss; one per line. Summed over live processes with their reaped children (`engine/usage.c`).
- **chroot:** every process in the machine's pid namespace; an exec helper's share from `wait4()` rusage.
- **qemu:** qemu and its passt: the vm's whole cost to the host.
- **docker, since 2026-10-20:** CPU and io from the cgroup `stats` call (counting ended execs); memory by Pss over its pid namespace, as cgroup usage counts page cache.
- **`--guest`, since 2026-10-25:** B.3's `(sub … (what stats))`, the agent's view in the same triple: cpu from `/proc/stat`, memory `MemTotal - MemAvailable`, io 0 (9p root). Refused on chroot and docker, sharing the host kernel.
- **`--over S`, since 2026-10-20:** two readings S seconds apart; CPU % of one CPU, io bytes/s, memory the second.

**`hull pause ID`, `hull unpause ID`, since 2026-10-23**

For fuzznet's sleeping peer. The clock runs on, the network stops answering; frames queue then count as `full` (Appendix D). `ps` shows `paused`; pausing twice or unpausing the unpaused is refused. The core resumes it before a stop or signal.
- **chroot:** SIGSTOP every process in the pid namespace, swept until all are `T`; SIGCONT to resume. Rejected: the cgroup freezer, the user may have no cgroup delegated.
- **vm, emu:** SIGSTOP to qemu (no monitor socket). **docker:** its `pause`/`unpause`; not run here.

**Addresses, §8.1**

- **127.107.x.y from the id:** FNV-1a mod 256×254 is x×254+y−1. The core adds `(address …)` before `create()`; a plan naming one is refused. `hull ps` shows it. Changing the formula moves every machine.
- **A clash takes the next free address and keeps it, decided by the holder 2026-10-29,** in `hull/machines/ID/address`, removed once the own address is free; said once on stderr and in core.log. Rejected: a better hash -- moves every address once and still clashes at the birthday rate.
- **Engines bind there:** qemu its listeners, docker its `HostIp`, chroot via pasta (§4.8). A plan with ports and no address is refused. 127.0.0.0/8 needs no root; two machines can publish one host port.
- Rejected: `port_endpoint()` and a core forwarder -- a copy of every byte to an address the engine can bind itself; it stays unwritten.
- `web.hull` is an NSS module (§8.1).
- **hull0's DNS relay** binds `SO_REUSEPORT`, so several cores share port 53.
- **A forwarded port's client** can meet an empty close while a machine starts, as with docker's.

**`hull ssh ID`**

§8.1's fallback: `/bin/sh -c 'TERM="$1" exec /bin/sh -l' sh "$TERM"` on a terminal, needing only `/bin/sh` (with no TERM, `/bin/sh -l`); refused without a terminal. Proxying to the machine's own sshd, `(ssh true)`, is in §8.1.

**Remote: `hull -H`, since 2026-11-05**

`hull -H ssh://[USER@]HOST[:PORT][/DIR] COMMAND`, or `HULL_HOST` (`cli/dial.c`): runs `ssh HOST hull dial`, which joins stdio to that user's core (starting one), so the protocol crosses unchanged.
- Rejected: `ssh -L` -- it leaves a socket file here and starts no core there.
- The plan is made here; `/DIR` is what relative paths mean there. Store commands (`build`, `images`, `pull`) are refused. `HULL_REMOTE_HULL` names the far program. The far core must speak this build's protocol.
- **Deferred by the holder, 2026-11-05: "let's try to stay away from network features for now and try to use ssh terminal for remote access features".** hull writes no network protocol and takes no fuzznet yet; `hull-root`'s and a broker's sockets check peers with `SO_PEERCRED` (§4.12).

**Open**

- **The shared encrypted protocol**, and whether hull takes fuzznet -- the holder's. Recommended 2026-10-22: local protocol unchanged; fuzznet for the two group-gated sockets; a `hull-remote` bridge for remote control; hull's needs (streams, larger messages, carriers) asked of fuzznet. Also open: fuzznet's maturity, and whether `hull-root` may link it.
- **Unexplained, seen once or twice:** a chroot stop under `(init …)` taking 11 s (suspect: a TERM before the image's init has its handler); `layered.conf` outliving its 60 s bound; `make check-virtualbox` failing at high load; a core told to go giving 125 not 143; a `hull kill` TERM not ending a chroot probe; two cores alive at once (2026-10-29), now said by `check_place`.

The section as it stood on 2026-12-01 -- the measurements, the faults that shaped it and the reasoning in full -- is in `doc/journal.md`, *§4.10 as it stood, 2026-12-01*.

### 4.11 The qemu engine, and the guest agent

**The qemu engine runs vm and emu machines as the user, on the host's own kernel: `engine/qemu.c`.** Nothing it does asks for root.

**What a user needs:** `/dev/kvm` for vm; `/dev/vhost-vsock` where open to the user (else a serial port, below); a kernel (below, Appendix F); `passt` for the network. A host without passt runs no qemu machine, rather than one silently without network.

**Classes:** vm is `-accel kvm -cpu host`. emu is `-accel tcg -cpu max` (an x86_64 guest's less AVX unless its libc needs x86-64-v3, §5.3), on the host's arch or, since 2026-11-03, a foreign one: arm64 (hull's own kernel since 11-08), riscv64, 32-bit arm, ppc64le and s390x on Debian's fetched kernels.

#### The machine

- **q35** (or a microvm, below) with an initramfs the engine writes into `$XDG_RUNTIME_DIR/hull/qemu-<pid>-<n>/`: the agent as `/init`, `/dev/console` (5:1), and the modules it needs -- 9p, vsock, virtio_net, overlay, virtio-rng -- with their `modules.dep` deps, in modprobe's order, xz as they are.
- **virtio-rng, since 2026-11-03:** without RDRAND a guest's `getrandom()` blocked for tens of seconds.
- **The host's modules, since 2026-10-22:** `/lib/modules/<release>` is a read-only share (to qemu and the agent) at that path, so a workload's own kmod `modprobe` finds them. Its place is made only above `(mutable overlay)`; in a directory used in place only where the place exists, never in the user's tree unasked.
- **Transport:** vsock port 1 by default.
  - `(tuning (qemu (transport serial)))`, since 2026-11-04, and what `(transport auto)` takes where `/dev/vhost-vsock` is not open (§6's virtio-serial fallback): port `hull.agent` behind `agent.sock` in the machine's directory, bound via `/proc/self/fd` (a long runtime path exceeds 108 bytes). Persists `cid 0`. After a host drops, the agent reads until it hangs up, then reopens the port, so the next host's stream starts clean. `hull doctor` reports the device `limited`.
  - `(transport uart)`, since 2026-11-04: a 16550 at the first ISA port, `hull.host=ttyS0`, for a guest with no virtio-serial (VirtualBox's engine) or a kernel with 8250 only. The agent sets it raw and writes `hull-agent ready`, which the engine reads before the wire begins. A UART never reports a hang-up, so `(on_disconnect keep)` is refused on it.

#### Shares and owners

- **Each share is qemu's 9p server or virtiofs (below), written in place as the user's.**
- **qemu runs in a user namespace where the user is root, since 2026-10-22,** so the guest sees the user's files as root's and setuid-root programs work (a real systemd's mount units need it). Devices are opened with the user's rights; passt stays outside. A chown to another id is not kept. Rejected then: virtiofsd in a user namespace (§5.2), not installed and needing root to install.
- **`(mutable overlay)`:** the share is read-only to qemu and to the agent (each alone holds); the agent mounts an overlayfs over it with a guest tmpfs upper -- for a directory in place, or for the host-side merged tree that layers or owners want (fixed 2026-10-25, netcfgd: a stored source had a plain 9p root, 20x slower writes and no module place). **Exception:** a kept `(upper …)` writes through the merged share to the host, 9p.
  - `/` takes the directory's owner, group and mode, setgid included (docker's `/` is root's, §4.9); a removal is a whiteout.
  - A read-only root is the share itself, read-only.
  - **Cost, declared emulated:** writes live in guest memory (half of it by default) and go with the machine.
  - **Rejected:** §5.2's upper layer over a second share on the host -- overlayfs's 000 `work/work` and 0:0 whiteouts fail against a 9p server running as the user (EACCES). `security_model=mapped-xattr` might pass; not tried.
- **`(owners FILE)`, since 2026-10-25,** as chroot's (§7), helpers in `engine/idmap.c`: the user's subordinate range is mapped into qemu's namespace by `newuidmap`, and each listed path chowned in the host-side merged tree (copied up to its tmpfs upper), so the guest sees `101:102` and the user's disk is untouched. Owners force the host-side overlay. Refused in place or with a kept upper (an owner on the user's disk, §7's trap). No range: they stay root's, logged. **`hull run` of a stored image writes the list from its manifest** (`store_sources` in `cli/hull.c`), except on docker. Lesson kept: a mechanism verified only by a hand-written spec is not the adopter's path.

#### virtiofs where it will work, 9p otherwise -- the holder's word 2026-11-07

`(share auto)` decides at each start; `(share 9p)` and `(share virtiofs)` pin, and a virtiofs pin that cannot hold is refused before start.
- **virtiofsd runs with `--xattr` and `--killpriv-v2`, since 2026-12-10,** so a file's capabilities work from a shared tree, `setcap` in a guest is kept by a build step, and `user.*` xattrs reach a volume as on chroot. `--xattr` alone made 4 KiB writes about twice as slow, the guest asking for a file's capabilities at each; with the daemon clearing them they were as fast as without either (3 interleaved runs, load 40), and a write by another still takes setuid and capabilities away. hull's kernel gained `EXT4_FS_SECURITY` for the block projection. **Not by 9p:** qemu's server refuses every `security.*` (EOPNOTSUPP, 10.0.13, on Debian's kernel as on hull's), so where no virtiofsd is installed a file's capabilities are not seen in a shared tree, which the machine says on its stderr as it starts; what the guest sets above its own overlay is.
- **virtiofs takes all of:** a virtiofsd listing `--translate-uid` and `--no-announce-submounts` in `--help`; a hard open-files limit of 524288 or more (it keeps a descriptor per inode looked up; past the limit the guest is refused everything); a kernel known to have virtiofs, or `(kernel hull)`; and a guest whose open flags are the host's (since 2026-11-20, `open_flags` in `engine/qemu.c`): FUSE passes them raw, and powerpc's and arm64's mean `O_DIRECTORY` on amd64.
- **Not under emu, since 2026-12-11.** TCG keeps a page's code translated and drops it when qemu or the guest writes the page; virtiofsd writes a file's pages into the guest's memory from a process of its own, unseen. A page used again then ran what it had held: on hull's kernel the second dynamic program started from a share, `sh -c "exec sleep 1"`, ended on SIGSEGV or SIGILL 2 runs of 2, its faults in `ld.so` between instructions. **Measured** to be the share alone: 9p and `(projection block)` 0 of 2; qemu 10.0.13 and 11.1.4, hull's kernels of 21 November and 10 December, ten CPU models and features and five boot options all 2 of 2; Debian's kernel 0 of 2, whose memory falls out otherwise. That the translations are the cause is read from how TCG works, not seen in it. Found by `make check-flip`, not run since virtiofs became the default under emu's own kernel; a pin under emu is refused.
- **Not fixable from hull:** the flag translation would be virtiofsd's; reporting it upstream is the holder's. A tree larger than the limit, all looked at, fails on any host; a pin takes that risk. Rejected: `--inode-file-handles=mandatory`, which does not start in hull's namespace.
- **Found by:** `HULL_VIRTIOFSD`, `/usr/libexec`, `/usr/lib/qemu`, `/usr/lib`, `/usr/bin`, PATH. **Hull does not fetch it, the holder's word 2026-11-09 (§11);** a package installs it, and `hull doctor` says which a vm has.
- **What it is:** one daemon per tree (root and each volume), started in qemu's namespaces, gone with qemu's connection; guest memory a shared memfd; `hull.share=virtiofs` tells the agent. The engine's small shares stay 9p. Options: `--no-announce-submounts` (else overlayfs refuses, `Object is remote`); ids the namespace lacks squashed to the user, ids it holds mapped to themselves. Daemons count in `hull stats`.
- **Weaker than 9p:** `--cache=auto`, so a host change can take a second to show.
- `test/virtiofs_test.sh`, `make check-virtiofs`, passes saying so where no virtiofsd is.

#### Kernels

- **`(kernel bundled)`, the default, is hull's own where `make kernel` built it, since 2026-11-09, the holder's word (§11);** else the host's or the fetched one. `(profile full)` keeps the host's (Appendix F's escape hatch; a workload wanting a host module outside hull's set). `vm.kernel.bundled` and `vm.profile.micro` stay declared emulated, said on stderr.
- **A microvm on hull's kernel, since 2026-11-07 (§5.2's micro profile, Phase 4's last item):** `-M microvm`, virtio on MMIO, PVH from `vmlinux-hull`. It takes all of: hull's kernel, `vmlinux-hull`, a qemu listing `microvm`, no host device, no UART, and at most 24 MMIO slots (fifteen volumes and segments). Anything else is q35. `pic=off` (else the kernel dies silently) and `isa-serial=off`. The engine says `hull.host=port` and the agent waits for its port. The initramfs is zero-padded to the page plus 64 KiB, since the microvm's top-of-memory writes met its tail.
  - **KVM's alone:** under TCG it hung before its console; emu stays q35.
  - **The host's kernel stays q35 and the default fallback**, since a machine may modprobe any host module.
  - **Rejected:** a microvm on the host's kernel (a fifth of a boot, not worth a new machine type); tuning q35's firmware and devices (a seventh of a run).
- **`(kernel "path:FILE")`, since 2026-10-25:** boots the file; the release is read from the bzImage (pointer at 0x20E) and that release's host modules shared where they exist, else no module list. Native, not emulated. An unreadable path is refused (125). **It must have virtio-9p, vsock and a virtio console (`console=hvc0`) built in**, or the host reads only `the guest agent never answered`.
- **`(kernel image)`, since 2026-10-25:** the image's `/hull/kernel`, otherwise as path; refused (125) where absent. **Which fits, netcfgd's framing:** `path:` where the kernel varies over one userland; `image` where kernel and userland travel as one artifact.
- A core left from an older build serves its old engine; the frontend warns of the skew (§4.10).

#### `(init PATH)`, since 2026-10-22

For a workload needing a real init (systemd, OpenRC). The agent forks: PID 1 execs the image's init, signals restored first; the child stays the agent, a subreaper.
- The init is checked first (`the machine has no init it can run`); if exec still fails, PID 1 reaps forever rather than panic the kernel.
- **The workload waits for PID 1's exec, since 2026-10-29,** by a close-on-exec pipe; a failed exec refuses it.
- It starts at once, not when the init is up: a systemd payload waits for `/run/systemd/private`, then `systemctl is-system-running --wait`.
- At its end the agent asks `/sbin/poweroff` and powers off itself after SHUTDOWN_GRACE, 20 s. Hostname and network may be the init's.
- **`/run`, since 2026-10-23:** `nosuid,nodev,noexec`, `mode=0755`, a tenth of memory, as initramfs-tools and dracut leave it, secrets in it; else a unit's exec restriction went unenforced.

#### Network

passt per machine on a socket pair to qemu's virtio-net (§8).
- **Fixed addresses** (slirp's): guest 10.0.2.15/24, gateway 10.0.2.2, DNS 10.0.2.3 forwarded to the host's resolver; the agent sets `lo`, `eth0` and the route by ioctl.
- **resolv.conf:** the agent's file bound over the machine's, made where the tree has none or a link and its writes are not the user's own directory's, as chroot makes it; read-only with the root. Until 2026-12-11 a tree without one, as most container images are, was left without, and a vm of such an image, or a build step on one, resolved no name while chroot and docker did: the suite's own tree had the file.
- **`--no-map-gw`:** the host's loopback stays unreachable, since a vm is the boundary §8 and Appendix D rely on.
- **Rejected:** qemu's `-netdev user` (same mapping, no off switch); passt forwarding ports (needs `--map-host-loopback`, which works both ways).
- **No pid file, since 2026-10-21:** Debian's AppArmor profile forbids it under `/run/user`; passt is found as the process whose fd 3 is the pair's far end. `--one-off`: it goes with qemu.
- **Cost:** a LAN host at 10.0.2.15 is unreachable.

#### Ports, forwarded over the agent's channels

- **Host:** each port bound on the machine's address (§4.10) before boot, a taken one refusing the start; each connection a channel, `(connect (ch n) (port n))`.
- **Agent:** connects to 10.0.2.15 on the guest port, so a guest-loopback-only server is not reached, as on docker.
- B.2's credit both ways; half-close supported; a client gone has the agent reset the machine's side (linger 0, since a shutdown left the writer blocked forever). A machine's end shuts every client socket.
- **udp:** a flow per client address, `(proto udp)`; datagrams up to 65,536 bytes; no credit -- dropped when the far end cannot take them; a flow ends after 90 s unused; 64 channels shared with execs.
- **Open:** why a core whose client-socket shutdown is removed still frees itself, untraced.

#### The guest agent, `agent/agent.c`

Built static as `hull-agent` beside `hull`. PID 1, per B.1:
- mounts `/dev`, `/proc`, `/sys`, loads `/hull/modules`, listens for one host;
- `spec`: hostname, the root share at `/machine` (read-only if asked), volumes, then moves `/machine` to `/` and chroots;
- `start`: the workload in its own session, with env, workdir, `no_new_privs`; 127 if not runnable; output on channel 0;
- end: `exited`, kill the rest, `bye`, power off once the host closes or after 3 s (§4.10);
- `stop` is SIGTERM then SIGKILL; `signal` takes the frontend's seven names.

**The host's side:** a random vsock cid, retried four times if taken; connect for up to 60 s; hello, `spec`, `ready`, `start`, `started`. An agent that never says goes as SIGKILL with the console's last line. `stop` kills qemu at its timeout plus 5 s. qemu has `PR_SET_PDEATHSIG`. A dead core's machine directories are removed by the next core's first machine.

**exec:** a channel per exec; pipes or a devpts terminal sized in B.3's `exec`, `(tty (cols n) (rows n))` or `(tty false)` -- `(tty true)` is refused. Output on 64 KiB credit; the workload's channel 0 too, since 2026-10-29, its host queue bounded at 1 MiB against an agent ignoring credit. stdin on the agent's credit, `eof` when closed. The exit follows the output. `stream_close` kills; unreported execs at disconnect are 137. `signal` and `winch` per channel.

#### A kept machine, `(on_disconnect keep)`, since 2026-10-21

- qemu without the death signal; `persist()` writes its pid, cid, directory, token, passt's pid, address and ports.
- The agent keeps the workload, holds its last 256 KiB of output, and powers off only once an ended workload's exit is told to a host.
- **A token**, 32 random bytes, since any local user can reach a vsock port: later hosts get only `hello` until `resume` with it. The boot window remains B.2's race.
- **Taking it back** (§4.10): the pid must be a qemu naming the directory, held by pidfd; ports rebound. Not that qemu: forgotten. An agent not answering: left for a later core.

#### Declared

A dir source in place or as an overlay, `command`, `workdir`, `env`, `hostname`, `volumes`, `cpus`, `memory`, `readonly_root`, `no_new_privs`, both `on_disconnect` values, `emu.cores_scale`; `ports` emulated (§6). Not declared: image refs, media, device passthrough. §4's example is refused on vm and emu for its image ref alone; its port is forwarded and `(ssh true)` provisioned from the image's sshd (§8.1). A foreign arch runs under emu on that arch's kernel (§5.0's qemu). `hull stats --guest` since 2026-10-25 (§4.10); `hull logs` the guest's own way is not yet the agent's.

**Untested:** a taken vsock cid, passt failing to start.

#### Sleep, `(sleep true)`, since 2026-11-11

The guest's own suspend, at the holder's asking (netcfgd's 10.773): its kernel freezes and resumes its drivers, not a host pause.
- **Why it constrains the machine:** virtio-fs refuses suspend, 9p never answers after, and a vsock reset makes the agent power off.
- So: q35 (microvm has no ACPI sleep), the agent on virtio-serial; refused at start: a root not `(projection block)`, a non-block volume, vsock or UART transport, arm64, hull's kernel (no suspend yet; the default is then the host's). qemu declares it; every other engine refuses at plan.
- **S3:** woken by the guest's RTC alarm or **`hull wake ID`** (QMP `system_wakeup`; refused when not asleep). Frontend `(wake (ch n) (machine m))`, answered `done`; the engine API's `wake`.
- **S4:** a sparse `swap.img` of memory plus a page, `hull-swap`; on a byeless exit with `S1SUSPEND` the engine `launch()`es a new qemu on the same disks with `hull.resume=1`, and the agent carries on mid-session.
- **Not yet:** s2idle, `freeze` -- no wake source tried brings it out under KVM.

The section as it stood on 2026-12-01 -- the measurements, the faults that shaped it and the reasoning in full -- is in `doc/journal.md`, *§4.11 as it stood, 2026-12-01*.

### 4.12 Pools, leases, hardware and the broker — built

Asked for by the holder 2026-10-22: machines, real hardware among them, allocated and reserved behind a test runner's interface. The core enforces a host's limits, and a test against a pool of qemu machines runs unchanged against boards.

**Terms** (`pool`, `slot`, `lease` settled, the holder's word, 2026-11-06):

| Term | Means |
|---|---|
| pool | named slots and a capacity |
| slot | one place a machine runs: room under the capacity, a named `(slot …)`, or a board |
| member | a named board or slot, with a priority |
| lease | slots held: id, pool, count, members, holder, end |
| queue | runs and reservations waiting, first come first served |

**Declared** in `~/.config/hull/pools.conf` (`$XDG_CONFIG_HOME`), read at each run; a machine says `(pool "ci")`, a J.1 key. **What a pool holds, the holder's word, 2026-11-06: any class, and it never chooses one** -- the machine's `(backend …)` stays the one line. Rejected: a mixed pool that picks the backend (moves the choice out of the spec); a pool per class (ties a spec to an inventory).

```
(pools
  (bench (capacity 4)                                   ; unnamed slots, priority 0
    (members
      (board "rpi4-a" (priority 5) (address "192.168.7.21"))
      (board "rpi4-b" (address "192.168.7.22"))
      (board "fpga"   (priority -10) (address "192.168.7.30"))
      (slot  "gpu"    (priority -10)))))
```

- **Software machines** draw on the capacity and `(slot …)` members, **hw** ones on `(board …)` members, neither counted against the other. `(slot "NAME")` buys exclusion and a name.
- **Budget:** `(memory "16G") (cpus 8)`, counted as plans declare (admission precedes the machine); one declaring neither, or more than the whole, is refused 125. Boards have no budget.
- **Default pool:** a software machine naming none is in `default` if the file has one, else unlimited, so nothing that ran before waits. A hw machine must name its pool.
- **`(priority N)`** steers what fills first, higher first, capacity at 0 before a member of 0; it does not forbid. **`(by_name true)`** forbids: given only to a lease naming it, listed last as `by-name`; with a priority too, refused.
- **The core chooses and the engine is told** `(member "NAME")`; a plan bringing its own is refused. A board in two pools is held in both.
- **Refused at once, 125, never queued:** what the pool has nothing for (a chroot machine in a pool of boards, a hw machine with no boards), an unknown name, every board broken, a pool of only by-name entries asked without a name.
- **The line** is first come first served among what competes; an entry a waiter names is not given to a later request.

**The runner's interface** (the per-user core, §4.10, admits):

| Command | Does |
|---|---|
| `hull run [--wait D\|--no-wait] [--lease ID]` | waits for a slot, said on stderr at start and each minute; takes a slot for its own length. No `--member`: a spec naming an entry ties it to an inventory |
| `hull reserve POOL [--count N] [--member NAME]... [--kind board\|slot] [--arch A] [--for D] [--wait D]` | prints the lease id alone on stdout |
| `hull release ID` | stops the lease's machines, frees the slots |
| `hull pool ls [POOL]`, `hull lease ls` | one line a record, fixed columns, `--json` (keys lowercased, `-` as null) |
| `hull board ls POOL`, `hull board fix NAME` | boards and the broken mark |

- Leases are files in `hull/leases/` (members, `until`); a kept machine's record keeps its pool, lease, member and declared figures, so the next core agrees.
- **`--for D`'s end stops the machine**, 79, as does a release: a slot still held past its time would make the end mean nothing to whoever waits.

**Scripted use, the holder's condition, 2026-10-22**: nothing spurious, invisible or too annoying under Jenkins. A design breaking one is wrong:
- Nothing prompts or needs a terminal.
- Fixed statuses: 75 no slot / unreachable (EX_TEMPFAIL); 77 refused by policy; 79 lease ended under the run; 125 hull's refusals.
- Every wait is said on stderr, at start and at an interval.
- Nothing ends that its caller gave no end; no default timeout.
- Stable output: `lease=$(hull reserve ci)` works.
- No hidden state: a file, a directory, documented variables only.

**The hw class** (`engine/hw.c`, engine `board`), on the holder's word that hw is generic and testable with hull: a board is any computer reached by ssh, its hooks commands.

`(board "a" (address …) (port …) (login …) (root …) (wait N) (power "CMD") (console "CMD") (health "CMD") (deploy "CMD") (arch …))`

- **A run:** power on (`on`/`off`/`cycle`), console as stderr, sshd waited for (60 s default), health, the tree sent by `tar` over ssh under `(root …)` (`/var/tmp/hull`) or laid by `(deploy "CMD")` (a flash or netboot, 30 minutes, tried twice), the command run under `unshare --root` (`-r` if not root), then the tree removed and power off.
- **No agent on the board** (§4.10's deferral): it needs ssh, `unshare` (util-linux 2.36+) and `tar`. `/proc` and `/dev` are not mounted, which the matrix says.
- **Recovery:** cycle and wait, redeploy, then marked broken in `$XDG_DATA_HOME/hull/boards/NAME.broken`. A workload's own 255 on a live board keeps its status; a gone board is 125.
- `hull exec` is ssh into the tree; `hull stop` honours `(stop_signal …)`/`(stop_grace …)`; `(ports …)` is `ssh -N -L` to the board's loopback, TCP only.
- **Declared:** `(mutable direct)` emulated; memory, cpus, volumes and `user` rejected at plan time.
- **`(ssh true)` is the board's own sshd and host key, the holder's word, 2026-11-06:** a board is not rebuilt, so §8.1's machine key cannot go there. Given up: a machine landing on another board meets another key, which ssh refuses.
- **Segments:** under `(network none)` the workload gets its own netns; `hull-agent nic-stdio` over a second ssh session relays its segment, no root on the board. The board's own network with `(segments …)` is refused.
- **Arch:** a board is its `(arch …)`; a machine gets only a board of its arch (none = any), refused at once where the pool has none.
- **Not yet:** volumes.

**`hull broker DIR`, cross-user limits, the holder's word, 2026-11-06** ("needs to work across networks in a clean safe fashion"). Per-user stays the default; a root service stays rejected (§7).

- **The core's pools with no engine:** DIR holds `pools.conf`, `leases/`, `core.sock` (0660, DIR's group). Refuses to start on a DIR or `pools.conf` not its account's or writable by others. Never idles out.
- **Client:** `(broker "ssh://pool@bench-host/srv/hull-broker")` or a local path in the pool; specs unchanged; `hull lease ls` gains HOLDER.
- **The network is ssh's** (§4.10's standing word): no port of its own; `hull broker-dial` joins ssh to the socket, `BatchMode`, timeout and keepalive.
- **Holder:** the peer's account by `SO_PEERCRED`, or a forced key `command="hull broker-dial --dir DIR --as alice",restrict`. Only the holder or the broker's account may end or use a lease.
- **Nothing the broker says is run:** board commands are the client's own `pools.conf`. Rejected: board definitions sent by the broker (hands every client's shell to whoever holds it).
- **A lost link frees nothing:** a lease ends by its holder or its time only. The core records `hull/held/MACHINE.LEASE`, and `hull broker-settle` retries every 30 s. Cost: a client gone for good leaves its entry held until the broker's account releases it.
- **A grant is held before use:** answered `(hold …)`, acted on only after `done`; unheld grants return on disconnect or after 30 s. Open: a lost `done` leaks one entry (two generals).
- **Times are seconds, never clocks:** the client stops by its monotonic clock, 79; 120 s grace.
- **Bounds:** frames schema-checked, 1 MiB; one holder at most a quarter of everything; silent connections closed at 15 s; table 256, line at most half; descriptors raised to 16384.
- A broken board is marked for everybody.
- **Not built:** reconciling a hold whose machine a client's disk lost, or a lease never reaching the core -- cleared by hand. fuzznet's group hop and any transport of hull's own stay out (the holder's word, 2026-10-22).

Rejected: tags for asking by capability, GitLab's way -- a later thing.

The section as it stood on 2026-12-01 -- the measurements, the faults that shaped it and the reasoning in full -- is in `doc/journal.md`, *§4.12 as it stood, 2026-12-01*.

### 4.13 Devices passed through, `(devices …)`

**Written 2026-10-29, at the holder's asking, its key's shape the holder's:** a machine is given host devices for testing against real hardware and for compatibility, by kind, each named by what survives a re-plug rather than by a bus address:

    (devices
      (usb (device (vendor "0403") (product "6001") (serial "A10K"))
           (device (port "1-4.2")))
      (serial "/dev/serial/by-id/usb-FTDI_…")
      (parallel "/dev/parport0")
      (node "/dev/gpiochip0" "/dev/i2c-1")
      (pci "0000:01:00.0"))

- **A USB device** is its `vendor` and `product`, four hex digits as lsusb prints them, with a `serial` to tell two of one part apart, or the `port` it is plugged into as sysfs names it, or both. A port follows whatever is in it, so a probe that re-enumerates under another id, into DFU or a bootloader, is still the machine's.
- **`serial`, `parallel` and `node`** are absolute paths, links followed: a `/dev/serial/by-id` name is the stable one for a port.
- **Found when the machine starts, not when it is planned** (`engine/hostdev.c`), since a board is plugged in, reset and plugged in again between the two: the USB device among sysfs's, refused where none or two match; its node, `/dev/bus/usb/BBB/DDD`, or the path's, a character or block device under `/dev` that **the user may read and write**, refused naming its owner, group and mode otherwise, since a udev rule or the group is the fix. Nothing is passed as root: this is the rootless form, and a device the user cannot open is the host's to give -- by a udev rule or a group, or, at the end of the line, by root mode's `(devices (root …))` (§7).
- **At most 16 devices a machine.**

**By engine:**

| | chroot | vm / emu (qemu) | docker |
|---|---|---|---|
| `usb` | its usbfs node bound into `/dev/bus/usb/…` | `usb-host` on a `qemu-xhci` of the guest's, by the host's bus and port, so a device that resets and comes back at a new address is followed | its usbfs node by `--device` |
| `serial` | the node bound in at its path | an ISA serial port, `ttyS0` to `ttyS3` in turn, the host's node behind it as qemu's `serial` chardev | the node by `--device` |
| `parallel` | the node bound in | an ISA parallel port, `parport0` to `parport2`, by qemu's `parallel` chardev, which is ppdev | the node by `--device` |
| `node` | the node bound in | refused: a host's node has no device of a guest's to be | the node by `--device` |
| `pci` | its VFIO group's node and `/dev/vfio/vfio` bound in, for a driver in user space | `vfio-pci,host=…`: the device itself in the guest | the same two nodes by `--device` |

- **chroot** binds each node at its own path in the machine's `/dev`, as it does null, a user namespace being able to bind a device but not make one, and a path the spec gave under `/dev` that is a link to it is made a link there too, so a program finds the device where it would on the host. A host pty is refused: its node is under `/dev/pts`, the machine's own devpts.
- **vm and emu** load the guest's drivers from the host's modules, as udev would on the host: `xhci_pci` and whatever `modules.alias` matches each of the USB device's interfaces' modalias, and `parport_pc` and `ppdev` for a parallel port; serial is 8250's, built in. The agent links each serial and parallel port's host path to the guest's own, from `/hull/devices` in the initramfs, so `/dev/ttyUSB0` in the guest is its `ttyS0`; devtmpfs is one for every mount of it, so the machine's `/dev` has them. A path under `/dev/pts` is skipped, being the guest's devpts. A vm has the PC's ports, four serial and three parallel, and a spec naming more is refused.
- **docker, since 2026-10-29,** passes each node by the create call's `Devices`, its `--device`, at its own path and again at a path under `/dev` the spec gave that links to it, since docker makes nodes and not links. Its devices are found when the container is made, a container's being fixed then, which for `hull run` is the moment before it starts. Each must be the user's to read and write, as on the other engines, although the daemon could open any: hull passes nothing as root. **Measured** in `test/docker_test.sh`: `/dev/char/10:200` given, read inside at that path giving EBADFD and its kind `10:200`; `/dev/ttyS0` the user may not write refused. **Sabotage:** the `Devices` list never sent failed both.

**Timing, which decides the engine for a device that cares** (isochronous USB, debug probes, bit-banged ports):

- **chroot is the host's own timing**: the bound node is the host's driver, nothing between. A device whose timing matters runs there first.
- **A vm's USB is qemu's usb-host over libusb**, every transfer a host transfer re-issued, with the guest's xHCI emulated. Bulk and interrupt devices work, a debug probe among them, slower in round trips, which is what a probe's speed is made of; isochronous transfers, audio and video, work with more latency and jitter, and a high-bandwidth one, an HD webcam, may not keep up. **emu** adds TCG's cost to every guest instruction, worse again. The answer for native timing in a vm is the whole USB controller by VFIO, its own PCI function, step 2 below.
- **A vm's serial port** is fine for a console or a protocol at a line rate; its modem lines are qemu's. **A vm's parallel port** is ppdev, every port access a trap and an ioctl, so a bit-banged parport device, a JTAG cable, is slow there and may not work at all; a program on chroot reaches ppdev directly.

**One machine's at a time, since 2026-10-29,** decided from the aims in the run that built it: a USB device, which qemu takes from the host's driver, and a serial or parallel port, whose bytes two machines would interleave, are held for the machine that started with them, and a second is refused while it runs, *…is another running machine's: a USB device, serial or parallel port is one machine's at a time*. A `node` is shared, `/dev/net/tun` or a gpiochip being opened by many at once. Every engine is in the one core, so one table holds them (`hull_hostdev_claim()`), all of a machine's or none, let go when the engine releases it. It is the smallest form of §4.12's lease and does not decide that design: one core's machines, not a broker's.
- **Measured** in `test/hostdev_test.c`: a machine's devices taken, taken again by it, a held serial port refused to a second with nothing of the second's held, a node shared, and devices let go taken by another; in `test/cli_test.sh`, `/dev/net/tun` as a `serial` port held while its machine runs, a second refused, the same node as a `node` given meanwhile, and the second given once the first is gone.

**Said before it fails, at the holder's asking:** a device whose timing a vm does not keep is warned of where the machine is planned and where it is run, without being asked for.
- **By kind, in the matrix:** `devices.usb` and `devices.parallel` are declared **emulated** on qemu rather than native, their notes saying what suffers and that chroot is the host's own timing, so `hull plan`, `hull check` and `hull run` print them as they print every emulated field, before anything starts. `devices.serial` stays native; chroot's devices are native and say nothing.
- **By device, when it is found:** a USB device with an isochronous endpoint, sysfs's `ep_NN/type` of `Isoc` on any of its interfaces, is named on the workload's stderr before it runs, as chroot says its one uid is mapped: *hull: USB device 046d:0825 on port 1-2 has isochronous endpoints, audio or video: through a vm's usb-host they keep time less well than on the host, and a high-bandwidth one may drop data; chroot gives the host's own timing*. The engine writes it into the initramfs as `/hull/notices`, and the agent writes it to channel 0's stderr alone, not an exec's.
- **Not told apart:** a debug probe from any other bulk device. Its vendor-specific class says nothing of timing, so the matrix's note covers it; a list of probe ids would be a guess kept current by hand.

**PCI by VFIO, `(pci "0000:01:00.0")`, since 2026-10-29,** step 2, at the holder's asking. The device is found in sysfs when the machine starts: it must be bound to `vfio-pci`, which an administrator does once, as root, for a device the host is to give away, and nothing hull does as the user; every other device of its IOMMU group bound to `vfio-pci` too, or to `pci-stub` or a bridge's `pcieport`, since a group is given whole; and its group's node, `/dev/vfio/N`, the user's to read and write. Each is refused naming what is wrong: no such device, no IOMMU group (`intel_iommu=on`), its host driver's name, the group member and its driver. A vm gets `-device vfio-pci,host=ADDRESS`, **the device itself, its own timing**, which is the answer to the timing paragraph above: a whole USB controller given this way makes every port of it native in the guest. VFIO pins every page of the guest's memory for the device's DMA, counted against the user's locked-memory limit, so a vm is refused where the limit cannot hold its memory and 64 MiB, the soft limit raised to the hard where that is enough. chroot and docker get the group's node and `/dev/vfio/vfio`, for a driver that runs in user space, DPDK's or SPDK's. A group is one machine's at a time, as a USB device is. **A pc machine takes `(devices (pci ...))` too, since 2026-11-13**, the same checks, claim and locked-memory refusal, as `vfio-pci,host=` beside its VGA: a whole GPU given this way is Windows' one route to native 3D on a consumer card (§5.2), shown on the card's own outputs, and refused unless the card is free -- bound to `vfio-pci` with its whole group, which is the administrator's once, as root. Four cards at most, within the argument list; a board has no PCI bus and is refused; its USB, serial and parallel ports are not given yet. **Measured** in `make check-vfio`: a pc machine in the guest given the NIC, its qemu holding the group's node. **Each card behind a PCIe root port of its own, since 2026-11-20**, where the machine has PCIe -- a vm on q35 or virt, a pc machine under `(machine q35)` -- as a card in a real slot has one above it: on the root bus a driver reading its link from the bridge above (`pdev->bus->self`) finds none, and `ib_qib` on a Debian 10 guest oopsed at probe that way with a QLogic QLE7340 on a DL180 G6 (inbox 20261120T0212Z), clean behind `pcie-root-port` in plain qemu. A pc machine on its default i440fx has no PCIe to put one on, so a PCIe card that wants its link read is given `(tuning (pc (machine q35)))`; the default stays i440fx, since a system installed on that chipset would see its hardware change under it. pseries and s390x have no root port either and keep the card on their bus. **Measured** in `make check-vfio`, 8 of 8: the nested vm's NIC under a bridge, class `0x060400`, and a q35 pc machine's qemu given the port before the card; with both ports taken out, those two cases fail and nothing else.
- **Measured** in `test/hostdev_test.c`, over a sysfs and groups of its own: a device not there, one in no group, one bound to its host driver, one whose group holds a device bound to another, and one whose group node the host has not, each refused with its reason; in `test/spec_test.c`, addresses of the wrong shape; in `test/cli_test.sh`, the kind planned on chroot and vm, a real PCI device of this host bound to its own driver refused naming it, and an address no device has. **Measured since 2026-11-12, inside a vm of hull's own,** where it had been *not measured … for want of [a device] bound to `vfio-pci`, which needs root here* -- the holder's word that day that such an item is tested with hull. `(tuning (qemu (iommu true)))` gives a guest q35's `intel-iommu` (interrupt remapping, caching mode so a vm nested in it may have a device, the guest booted `intel_iommu=on`; never a microvm, and refused on arm64 and riscv64), so the guest's root can do what an administrator does once on a host. `make check-vfio`, `test/vfio_test.sh`: in such a vm from the host's tree, the guest's root binds its own NIC to `vfio-pci` in a group of its own and gives the group's node to the user; as the user, a chroot machine's driver in user space -- the probe's `vfio` step: a type 1 container, the group viable, the device's regions -- has the device; a vm nested in the guest is refused where the user may lock 8 MiB, naming its 256, and given the NIC on its bus once the limit is raised. **Sabotage,** the key adding no IOMMU: every case fails, the guest's NIC in no group. The key is the user's too, for software that drives a device from user space, DPDK's or a vm manager's, tested against a guest's IOMMU.

**A chroot machine follows its USB device when it re-enumerates, since 2026-11-13,** as qemu does by port: a board reset or a probe's firmware flashed leaves the bus and comes back at a new address, its old node gone, and a node bound in at start was left pointing at nothing. The init keeps the host's `/dev/bus/usb` bound at `/dev/.hull-usb`, a mount of the machine's own namespace -- which a bind needs its source to be -- and covers it with an empty tmpfs once it holds a descriptor of it; the core reads the kernel's uevents, as any user may, taking only the kernel's own, and where the device is added at its port again under another node sends the init the old node and the new, which drops the one and binds the other at its own path by `open_tree()` and `move_mount()` from beneath the cover. Nothing of root's. **Not followed:** a node root mode remade for the user, whose remaking is hull-root's; a machine whose init is the image's, `(init …)`, which reads nothing from the core; and a machine kept and taken back by a later core, which does not watch. The machine's root, having every capability in its user namespace, could lift the cover and see the other nodes of the host's USB buses, which the user can already. **Measured** in `test/usb_test.sh`, which `make check-usb` runs, inside a vm of hull's own whose guest root makes a device of `dummy_hcd` and a configfs gadget and gives the user its node: a chroot machine given it lists its bus as that node alone; the gadget unbound and bound, the device back at another address, and the bus then lists the new node alone, a char device `189:N` of the new address; **sabotage,** the init ignoring the core's word: the old node listed and the new one absent, the case fails. In `test/hostdev_test.c`, the uevent: a device added at its port found with its node, and another port, a port's suffix, an interface, a node outside `/dev/bus/usb`, a pair without its NUL and a removal each refused.

**A ConnectX NIC's virtual functions, asked 2026-12-07 ("can we use the VF interfaces on our connectX NICs in hull?") -- yes, as any PCI device by VFIO, a VF to a vm.** This host's card is a ConnectX-3 Pro, `0000:05:00.0`, `mlx4_core`, its firmware offering 8 VFs (`sriov_totalvfs`; openmlx4 sets `NUM_OF_VFS`), none made. What the administrator does once, as root, and nothing hull does as the user:

1. **Make the VFs.** Two layers. **The firmware** offers them: `SRIOV_EN` and `NUM_OF_VFS` in the card's NV configuration, here already 8 (`sriov_totalvfs`), each a `15b3:1004` function at offset 1, stride 1 from the PF -- `0000:05:00.1` on; openmlx4's `config set NUM_OF_VFS` raises it (16 measured on another card), taking effect at the next power cycle. **The driver** makes them: `mlx4_core` has no `sriov_configure` (Linux 6.12's `mlx4/main.c`), so writing `sriov_numvfs` does not; they are its `num_vfs` module option, read when it loads -- per port as `num_vfs=P1,P2,BOTH` where wanted -- and this host has it loaded with none. Debian's rdma package already put `/etc/modprobe.d/mlx4.conf` here with the line commented out: `options mlx4_core probe_vf=0 num_vfs=7` uncommented (at most the firmware's 8), then `modprobe -r mlx4_en mlx4_ib mlx4_core && modprobe mlx4_core` -- or a reboot, and the initramfs rebuilt where mlx4 is in it -- which drops both ports for the moment (eth2 and eth3 were down here, the default route on eth0). `probe_vf=0` leaves the VFs to no host driver, so none needs unbinding; each is in an IOMMU group of its own where the platform's ACS allows.
2. **Give one to VFIO**, `echo vfio-pci > /sys/bus/pci/devices/0000:05:00.1/driver_override; echo 0000:05:00.1 > /sys/bus/pci/drivers_probe`, and its `/dev/vfio/N` to the user, by a udev rule.
3. **Raise the user's locked memory:** VFIO pins all of the guest's memory, and this host's limit is 8 MiB, soft and hard, so every such vm is refused, naming `memlock` in limits.conf or `LimitMEMLOCK`, until it is raised past the guest's memory.

Then `(devices (pci "0000:05:00.1"))` on a vm. **What hull does, since 2026-12-07:** a vm given a PCI device boots the host's kernel -- hull's has no NIC drivers -- and the engine loads the device's driver in the guest by its modalias, as it does a USB device's interfaces' (`hull_hostdev_pci_drivers`, `engine/hostdev.c`), with the companion its driver would ask modprobe for, which the initramfs has not: a ConnectX-3 VF's `mlx4_core` and `mlx4_en`. A PCI device had reached the guest's bus with no driver loaded, no interface made. `(tuning (qemu (iommu true)))` also boots the host's kernel now: hull's has no IOMMU or VFIO, so `make check-vfio`'s guest found its NIC in no IOMMU group once `vmlinuz-hull` was built beside hull. **Measured:** the lookup in `test/hostdev_test.c` (a VF's modalias to `mlx4_core` and `mlx4_en`); `make check-vfio`, 8 cases, its nested guest's NIC now with a driver bound. **Measured 2026-12-07, the holder having done steps 1 to 3 on this host (ml350g6-01):** `num_vfs=4` gave `0000:05:00.1` to `.4`, IOMMU groups 45 to 48; VF 1 given to a vm by `(devices (pci "0000:05:00.1"))` is the guest's `0000:01:00.0`, `mlx4_core` and `mlx4_en` loaded by the engine, and two Ethernet interfaces of its own, one per card port (`num_vfs` had covered both), beside hull's virtio NIC. **A fourth step this host needed: interrupt remapping.** Its IOMMU reports remapping (DMAR `ecap` bit 3) but Linux does not use it -- the 5500/5520 chipset erratum -- its interrupts `IO-APIC` and `PCI-MSI`, not `IR-`; so VFIO refused the container ("Failed to set iommu for container: Operation not permitted") until root set `vfio_iommu_type1`'s `allow_unsafe_interrupts` to Y, at runtime under `/sys/module` or by a modprobe option -- a guest holding the device then able to forge interrupts to the host, fine for one's own test vms. hull now says so where qemu says only "Operation not permitted" and the parameter is N. Also learnt: limits.conf's memlock reaches only a session begun after it, so a running session's processes keep 8 MiB until root raises it with `prlimit --pid`. **Not measured:** traffic over the VF, both card ports being down here (no carrier).

**A device's holding outlives its core, since 2026-11-14:** a vm under `(on_disconnect keep)` writes its devices' nodes into the state it is kept by, and the core that takes it back claims them again, so a second machine asking for one is refused by hull, naming it, rather than left to qemu's own error -- measured in `make check-vfio`, a kept vm holding the guest's NIC, its core killed, taken back by `hull ps`, and a vm asking for the NIC refused; with the claim taken out, the case fails. Root mode's remade nodes are not carried over. **Not yet:** a holding that reaches across cores, which is §4.12's lease and broker; SPI, which rust-vmm's `vhost-device-spi` serves but Debian 13's qemu 10.0 has no vhost-user device to attach it to, `-device help` listing GPIO's and I2C's only. **A GPIO chip and an I2C bus of the host's, since 2026-11-18: `(devices (gpio "/dev/gpiochipN") (i2c (bus (path "/dev/i2c-N") (clients "0x50" ...))))` on a vm.** The qemu engine runs rust-vmm's `vhost-device-gpio` or `vhost-device-i2c` per chip or bus, as the user, on the node's number and, for I2C, the clients the guest may address -- the daemon asks for them, and a client not named is not reachable, which keeps a guest off a host's PMIC or EEPROM; it waits for the daemon's `vhost-N.sock0` in the machine's directory, attaches `vhost-user-gpio-pci` or `vhost-user-i2c-pci` to it, shares the guest's memory as vhost-user needs, loads `gpio_virtio` and `i2c_virtio` where the kernel has them, and ends the daemon with the machine; a daemon that ends before it serves refuses the start, its own word in `vhost-N.log`. `make vhost-device` builds the two by cargo at a pinned commit, `21f1333`, into the user's cache, where the engine looks before `PATH`: crates.io carries only their 2023 0.1.0, the lockfile wants a newer rustc than Debian 13's 1.85 so the build resolves for the installed one, and the GPIO one wants libgpiod v2, Debian's package unpacked beside it rather than installed. `kernel/common.config` gains virtio GPIO and I2C, gpio-sim and i2c-stub, **none of which Debian's 6.12 builds** -- so on Debian's kernel a guest has the device and no driver for it, and `(kernel hull)` is the one that drives it. **Measured** in `make check-vhost` (`test/vhost_test.sh`), the host a vm of hull's own whose root makes an I2C bus of i2c-stub with a client at 0x50, a vm nested in it given the bus as the user: the daemon serves and the guest has virtio I2C's function on its PCI bus. **Both end to end since 2026-11-20,** with hull's kernel built: the nested guest's virtio I2C bound and a byte read from 0x50 through the bus, and its virtio GPIO bound with a gpiochip of its own -- `make check-vhost` 5 of 5. Three faults stood between, each found by that run: hull's kernel had no KVM, so the outer machine, which needs gpio-sim and so hull's kernel, could not host the nested one (`kernel/x86_64.config` gains KVM and vhost-vsock as modules); the virtio GPIO and I2C drivers and i2c-dev were modules, and a guest on hull's kernel is given none by the engine and has no udev to load one, so they never bound (built in now, as every driver hull's kernel boots with is); and qemu 10.0's `vhost-user-gpio-pci` offers queues of 1024, which it has no property to lower, where vhost-device-gpio refused over 256 -- its start failed and qemu's teardown aborted on `i != mr->ioeventfd_nb` in `memory_region_del_eventfd`, which reads as qemu's bug and is not. **hull carries one patch to rust-vmm's source for that, `vhost-device-patch/0001-gpio-queues-of-1024-as-i2c-s.patch`, raising gpio's limit to i2c's 1024**, applied by `make vhost-device` to a checkout at the pinned commit, idempotent, and failing at that step should it stop applying; upstream's main still says 256, so it is one to offer upstream whole. The suite also read the driver as `gpio-virtio` where the kernel names it `gpio_virtio`, so the GPIO case had silently not run. **Found:** in a vm of `dir:/` the user's files are root's, so a daemon under the user's 700 `~/.cache` is not the nested user's to run; and a `chmod 666 /dev/$chip` with `$chip` empty took the search bit off `/dev`, which surfaced as `/dev/kvm is not open to this user` with the node itself 666. **A USB device on another host, since 2026-11-18: `(devices (usb (device (vendor V) (product P) (host "[USER@]HOST"))))` on a vm.** The qemu engine starts one ssh per such device, the user's own with the user's config and keys, running Debian's `usbredirect --device V:P --as 127.0.0.1:PORT` on that host and forwarding the port to `usbredir-N.sock` in the machine's directory, which qemu's `usb-redir` on the guest's xHCI connects to, again until the far side listens; the ssh, and so usbredirect, ends with the machine. usbredirect chooses by ids alone, so a serial or port beside `host` is refused at plan, and the far host needs the device's node open to the user, as here. **Not yet:** a far port already taken leaves the machine without the device, usbredirect's own word in `usbredir-N.log`; chroot and docker refuse such a device at start rather than plan. **Measured** in `make check-usbredir` (`test/usbredir_test.sh`): a vm of hull's own is the far host, its root making a `dummy_hcd` gadget, installing Debian's usbredirect and running an sshd on its loopback; a vm nested in it, given the device by an ssh alias for that sshd, finds the gadget's 1d6b:0104 on its own bus. **Found:** OpenSSH reads `~/.ssh/config` from the passwd entry's home, not `HOME`, so the rig's alias is the guest's `/etc/ssh/ssh_config.d/`; and a check on the vendor 1d6b alone passed with nothing redirected, every root hub being the Linux Foundation's 1d6b, so it checks both ids.

- **Measured** in `test/hostdev_test.c`, over a sysfs tree of its own: no device, two of one part, one by its serial, a serial no device has, ids in upper case, one by its port, a port and ids that are not its, an empty port, no sysfs, and a root hub and an interface carrying a device's ids not taken for one; a node only root may write refused, naming its owner, group and mode; each interface's drivers by `modules.alias`, each once, and a port that is a prefix of another's given none; a bulk endpoint, an isochronous one, and another port's; a node, a link to one, a file, a path not there, and a node the user may not write. In `test/spec_test.c`: the forms above taken, and each half of a pair alone, a serial without ids, an empty device, ids not four hex digits, ports malformed three ways, a relative path, an empty kind and an unknown one refused with their paths. In `test/cli_test.sh`, on chroot: `/dev/net/tun` bound in, read inside giving EBADFD, which a plain file cannot, and its `kind` its own `10:200`; `/dev/char/10:200`, a link under `/dev`, made a link inside and read through; a tree with no `/dev` refused; a file, a missing path, `/dev/ttyS0` the user may not write, no USB device of the ids, and a real USB device of the host's this user may not write each refused with its reason; the plan's kinds on chroot, vm and emu, the vm's USB and the emu's parallel port warned of by a plain `hull plan`, chroot's not, and docker's refusal. In `test/qemu_test.sh`: a host pty as a vm's serial port, the guest's `ttyS0` line reaching the far end held by the test; and a USB device not plugged in refused before qemu starts. **Sabotage,** in a scratch copy: the bind into `/dev` removed failed four named cases, the refusal of a tree with no `/dev` removed one, `devices.usb` declared native one, and isochronous endpoints never seen one. **Not measured here,** for want of a device this user may write: a USB device given to either engine, its drivers loaded in a guest, and the per-device notice reaching a workload; a parallel port; and the agent's links in the guest, whose only port here is a pty, skipped as under the guest's devpts.


### 4.14 The GUI and TUI: `hull-gui`, since 2026-11-09

At the holder's asking (2026-11-09), modelled on VirtualBox's manager. One Qt Widgets program, `gui/`, built by `make gui` into `build/hull-gui`. With qtty (vendored at `qtty/`) the same widgets draw on a terminal: `hull-gui --tui`, a name ending `-tui`, or no display. Without qtty it is the window alone.

| Part | What it does |
|---|---|
| Machine list | machines added (a `hull.conf` each, one row per machine of a `(machines …)` file, compose file or Vagrantfile), each `~/hull/NAME/hull.conf`, and every machine the core holds; kind, state dot (desktop only), backend; right-click menu; double-click or Enter starts a stopped one, shows a running one's screen |
| Details tab | VirtualBox's sections, a line only where the machine says something: General, System, Display, Storage, Network; then Plan, `hull plan --explain`'s verdict per field (`LINE:COL FIELD: VERDICT`) |
| Screen tab | desktop only, shown on Start for a machine whose screen it is (since 2026-12-06), as VirtualBox opens a machine's window: the selected running machine's local display, or where it has none its `(display vnc)` by hull-gui's own VNC client -- a phone's clicks and drags its taps and swipes; Detach opens it in its own window |
| Output tab | a run started here, else the core's log, followed |
| Usage tab | `stats` every 2 s: CPU, io, Pss |
| Network tab | the plan's segments, each port's counters; impair, tamper, inject, capture, Clear, Link Down, as `hull segment NAME VERB` |
| Pools and Leases | `pools.conf`'s pools and the leases; Reserve (`--no-wait`), Release, board Fix |
| Images | the store's refs: Pull, Push (`hull push REF IMAGE`), Remove, New Machine on one |
| Settings (F3) | pages System, Display, Storage, Audio, Network, Shared Folders; each field offers *Default*; greyed while running; a phone's `(tuning (mobile ...))` too: screen width, height and density, GPU, acceleration; a vm's or emu's Storage page, its NOR flash and eMMC, Add Flash and Add eMMC making an image of a size the engine takes (since 2026-12-07) |

New (Ctrl+N) makes a phone too, since 2026-12-05: backend `mobile` replaces the source list with the phones this host has -- `android:API/TAG/ABI` per x86 system image in the SDKs the emulator engine searches, and `cuttlefish:DIR` per set `hull cuttlefish fetch` keeps -- hides 3D, sound and overlay, which a phone does not take, and moves a Cuttlefish's screen to VNC, the one it draws. **A file New writes is kept only where `hull plan --explain` rejects no field** (since 2026-12-05): a screen a container cannot show, say, is named in the dialog and the files New made removed, rather than refused at Start -- the planner's verdict, not a second reading of which engine takes what, so a phone offered `(display local)` unasked (moving the backend down passed pc, which sets it) cannot recur in another shape. Settings holds a change to the same on OK, refusing only what the change brings, so a field written by hand that the planner already rejects does not hold up the rest (`planner_refusals`, `gui/src/machine_list.cpp`).

Actions and keys: New Ctrl+N, Add Ctrl+O, Import Ctrl+I (`hull import --machine FILE DIR`), Export Appliance Ctrl+X (`hull export --bootable -f FILE [NAME] X.ova`, `~/NAME.ova` offered), Settings F3, Edit hull.conf F4, Snapshots F2, Clone, Remove, Start Ctrl+S, Stop Ctrl+T, Save State F11 (`hull stop --save ID`), Power Off (KILL), Cut Power (`hull stop --power-cut`, a vm's or a PC's, since 2026-12-06), Pause Ctrl+P, Resume Ctrl+R, Terminal F7, Screen F8, Commit to Image F6 (`hull commit ID REF`), Change Medium F9 (`hull media change ID DRIVE [IMAGE]`), Insert Ctrl-Alt-Del Ctrl+Alt+End, Take Screenshot F12 (a pc's or a phone's), Install App Ctrl+Shift+I (a running phone's: an .apk by `hull exec ID -- pm install -r -g -S SIZE`, the file its stdin; a path typed under qtty, as Add's), Refresh F5, Quit Ctrl+Q. Help holds About.

**Decisions:**
- **It speaks the core's protocol itself** (`gui/src/core_link.cpp`) with the CLI's C, linked as `build/libhull_client.a`; one request per connection through the event loop, so a slow `stop` never blocks the window. Nothing reads the protocol a second way.
- **A machine is started by `hull run` as the window's child**: planning is the frontend's (§4.7), and a planner here would be a second reading of `hull.conf`. Closing with runs open asks; each machine then does what its `on_disconnect` says.
- **It never starts or replaces a core**; its hello names no build. No core: `core: not running`.
- **What it saves is the user's choices only** (`~/.config/hull/hull-gui.conf`): added files, and home machines taken off the list (`removed`). A core's machine is never saved.
- **A row's id follows the CLI's `machine_id()`**, read from `hull plan --resolved`; a `(machines …)` file is planned whole, and Add counts each name once.
- **New writes a `hull.conf`** (`gui/src/new_machine_dialog.cpp`) from common keys; an empty field is left out so the spec's default holds; never over an existing file; a value the spec could not hold is refused. For `pc` (or `virtualbox`, a VDI) it offers an installer disc and a new 32 GiB disk made by `qemu-img`, writing `(source "media:cdrom")`, `(mutable direct)`, NAT and the drives; Settings' Boot from later moves it to the disk.
- **Settings writes only what changed**, in place (`spec_value`, `spec_with`): *Default* is the key's absence; untouched OK writes nothing (*a config file records choices*). Storage, ports and folders are `record_list`s, a form rewritten whole only where its list changed. Resize grows a disk by `qemu-img resize`, never shrinks. Chipset, Firmware, TPM and Graphics for a PC alone. A file of several machines is refused.
- **`~/hull` is the machines' home** (`machines_home()`, holder 2026-11-24), as `~/VirtualBox VMs`: New's folder `~/hull/NAME`; its machines listed on opening (`found_in`). Remove offers *Remove Only* or *Delete All Files* (to trash), refused while running. Clone copies the folder by `cp -a --reflink=auto` and sets the clone's hostname (`with_hostname`); stopped machines only. Import's own verb because `hull import IMAGE DIR` already means a media collection (§3.10).
- **Images, Pools and the Network tab run the CLI** (`--json` where it exists): the store needs no core, and a second reading of netem's words would drift. A lease is the core's and outlives the window.
- **Edit** opens `$VISUAL`/`$EDITOR`/`vi` on qtty's terminal and replans on exit; on a desktop `xdg-open`, Refresh replans. **Terminal** is `hull exec -t ID /bin/sh`, in `$TERMINAL`/`x-terminal-emulator`/`xterm`, or `Qtty::shell_out`.
- **Start on a plan refused where `--accept TOKEN` would honour it asks**, the token kept for the session, never saved; `root:` tokens never offered (§7).
- **Stop waits on the guest's grace (§5.0)**; three seconds in, a question offers Power Off (default) or Keep Waiting. Rejected: a status line alone, which says nothing about what to do.
- **Screen** (F8) is hull's own window for a local display; for `(display vnc)` only, port 5900 probed and hull's own window again, by its VNC client (`gui/src/vnc_view.cpp`, since 2026-12-01: RFB 3.8 with no password, raw frames and DesktopSize, the mouse and keys by X keysyms -- enough for qemu's VNC, the one way out of a Cuttlefish phone's qemu, which has no D-Bus display), then an outside client where that cannot connect (`vncviewer`, `xtigervncviewer`, `remmina`, `krdc`, `xdg-open vnc://`), or the address under qtty. The Screen tab's D-Bus listener exists only while shown, so a hidden screen costs qemu nothing. The window closes when the machine ends.
- **Input captured as VirtualBox's**: a click takes the keyboard, and a relative (PS/2) mouse as deltas, asked of qemu at each click; **Right Ctrl gives both back**, keys staying the host's until a click; focus loss gives them back; while captured the screen claims every shortcut. The capturing click and its release are kept from the guest. Regions qemu sends as pixels are drawn.
- **Shortcuts avoid qtty's editing keys** (Ctrl+A, E, K, U, W, D, L); under qtty menu actions carry no mnemonic and `Qtty::set_keyboard_conventions(true)` is on. Detach is `De&tach`.
- **Icons**: `gui/src/icons.cpp` sets kdeglobals' theme, else one that draws; every icon has a fallback; toolbar icon over word. `packaging/se.vibes.hull-gui.desktop`, SVG and PNGs; dark palette by qtkit (`HULL_THEME=dark|light`).
- **`make install`** puts hull and what it reads in `PREFIX/libexec/hull`, `PREFIX/bin/hull` a link, `hull-gui` beside hull, `hull-gui`/`hull-tui` linked in `bin`. Rejected: `lib/hull` -- these are programs, and `libexec/hull` already holds the setuid helper.
- **`--picture FILE [--tab NAME]`** draws the window as a PNG; `make screenshots` (`tool/screenshots.sh`) makes `doc/screenshot/hull-gui.png` on demo machines.
- **Tests compile at `-Os`** as `gui.pro` does. Suites: `make check-gui` (`test/gui_test.sh`, qtty; `test/gui_desktop.sh`, `test/gui_screen.sh`, `test/gui_mouse.sh` under `xvfb-run`), `make check-screen`.
- **Rejected:** VirtualBox's preview thumbnail -- the Screen tab is one tab away and a copy costs a listener.

**Open / not yet:**
- secrets that prompt (`exec:`, `age:`); a run here has no terminal.
- **`-H` remote cores, decided against for now**: an ssh per request or a multiplexer; `ssh HOST hull-gui --tui` gives the whole manager.
- a form for keys New does not ask; Edit covers them.
- A stopped machine stays `exited` until its frontend goes; nothing offered on it.

- Under qtty: Import's Ctrl+I is Tab on a terminal, so Import is reached by F10 and the Machine menu; the list's state dots and kind icons are desktop-only, costing the cells a name needs.

The section as it stood on 2026-12-01 -- the measurements, the faults that shaped it and the reasoning in full -- is in `doc/journal.md`, *§4.14 as it stood, 2026-12-01*.

## 5. Engines

### 5.0 Engines are plugins — the backend set is open

The driver interface is Hull's **stable plugin API**: `plan(spec) → Plan`, `create/start/stop/destroy`, `exec`, `logs`, `port_map`, `stats`, plus a **capability declaration** -- the engine's column of the §6 matrix, published by the engine rather than hardcoded in Hull. Everything the CLI exposes goes through it, so backends are interchangeable; an engine is a shared object or helper binary behind a C ABI.

- **Classes** -- ns, vm, emu, dos (since 2026-10-29) and pc (since 2026-11-05) -- define the matrix rows, the ingress contract and the migration analysis. **Engines** implement classes.
- `(backend …)` takes a class (the host's default engine of it) or an engine by name. A named engine of another class with a PC's media -- `(media …)` or a `media:` source -- resolves to its PC sibling, NAME-pc (`plan/registry.c`).
- The conformance suite tests class guarantees, tagged per capability, so a third-party engine runs exactly the subset its declaration claims and is held to it. Engine deltas overlay the class column.
- **Spec fields an engine does not know are `rejected`, never ignored**: the matrix makes partial engines safe rather than broken, and "switch backend" stays a one-line change.
- **Reserved pigeonholes:** the target is *an isolated execution environment over a directory of files*. Engine names are reserved (name, class, capability shape) before implementation, so specs and docs cite them stably.

| Engine | Class | State |
|---|---|---|
| docker | ns | first wave, adapter |
| qemu | vm (KVM), emu (TCG) | the reference engine |
| virtualbox | vm | since 2026-11-04 (§12, phase 2) |
| virtualbox-pc | pc | since 2026-11-27 |
| vmware | vm | first wave, adapter (Workstation/Fusion) |
| chroot | ns | second wave, native and rootless (§4.8); crun dropped 2026-11-30 (§11.10) |
| microVM profile | vm | second wave, bundled kernel (§5.2, Appendix F) |
| hyperv | vm | reserved slot, Windows hosts |
| dosbox | dos | since 2026-10-29 |
| dosemu2 | dos | since 2026-10-29 |
| qemu-pc | pc | since 2026-11-05 |
| 86box | pc | since 2026-11-14 |
| podman, Wine, user-mode Linux, wasm runtimes | -- | admitted, not built |

**First wave** adapts what users already have: maximum reach, minimum novelty. **Second wave** delivers the rootless promise the adapters cannot, and slots in with no spec change because classes, not engines, define the contract.

#### docker

- Drives dockerd's API: spec → container config; `ports`, `volumes`, `env` map directly; `hull exec`/`logs` ride Docker's streams.
- **Inherits dockerd's root daemon and security posture**; the rootless goal (§7) is the native ns engine's.
- `(mutable overlay)` on a dir source: a cached `docker import` of the tree.
- **`(mutable direct)` on a dir: rejected until 2026-10-31, now emulated** (`engine/docker.c`'s `frame_direct`). Docker cannot bind over `/`, so the image is an empty frame and each top-level entry is a bind of its own, read-only under `(security (readonly_root true))`.
  - Docker creates its mount points as root inside a bind, i.e. in the user's tree. So each place it mounts (`/sbin/docker-init`, its three `/etc` files, `/run/hull/secrets`) is resolved in the tree, symlinks followed inside it, and every directory above is split: the frame's own, root's, 0755, its entries bound one by one.
  - A symlink at the top or in a split directory is the frame's, never followed on the host. `/proc`, `/sys`, `/dev` and the three `/etc` files are docker's.
  - **Differs from chroot, never silently:** a new entry at the top or directly in a split directory fails EACCES. Refused: a volume whose guest path is not in the tree; owners, layers, an upper, a volume's stack, an export.
  - The frame is imported as `hull-dir:<digest>`, labelled as an import so gc treats it as one.
- **podman** (not built): nearly free, same API; `--rootfs` makes direct dir sources native and restores rootless.

#### qemu

- No daemon; vm by `accel=kvm`, emu by `accel=tcg`, with everything §5.2–5.3 describe (virtiofs, vsock agent, micro/full profiles).
- **Host arches, each tested without its hardware** -- the holder's word, 2026-11-11: "other arch tests do not need hardware, you already have hull to do these tests." `make check-ARCH-host` boots that arch's Debian under hull's emu, builds hull there and runs `make test`, then a machine of that arch inside.

  | Host | Since | Own-arch vm | Test |
  |---|---|---|---|
  | x86_64 | -- | | |
  | aarch64 | 2026-11-11 | `-M virt,gic-version=host -cpu host` | `test/arm64_host_test.sh` |
  | riscv64 | 2026-11-12 | `-M virt` | `test/riscv64_host_test.sh` |
  | s390x | 2026-11-13 | `s390-ccw-virtio` | `test/s390x_host_test.sh` |
  | ppc64le | 2026-11-24 | `pseries` | `test/ppc64le_host_test.sh` |

- The guest's arch is `(arch …)` or the host's: the host's own runs as a vm under KVM, another under emu with its fetched kernel (`hull kernel fetch --arch amd64`) and agent `hull-agent-ARCH`; `make` builds `hull-agent-amd64` on other hosts where x86_64's cross compiler is installed. chroot runs a foreign tree by qemu-user.
- An arm64 emu machine has EL2 (`virt,virtualization=on`), so a vm inside it has `/dev/kvm`.
- A riscv64 host's kernel is `vmlinux-RELEASE`, not `vmlinuz` (`engine/kernel.h`), read so by `hull doctor` too.
- s390x's and ppc64el's Debian qemu ship no option ROMs, so those guests' cards get `romfile=`.
- A TCG boot is given five minutes, `(tuning (emu (boot_limit …)))` to change it; a refusal quotes the console.
- **Limits:** the cli, store, pull and build suites are timed for a native host, so under emulation are run, not held. Not working or unmeasured: amd64 under emu in an emulated arm64 (soft lockups); amd64 on riscv64 (no cross compiler); KVM on POWER.
- Rejected: `-cpu max,pauth-impdef=on` under TCG -- no faster.

#### virtualbox

- VBoxHeadless in a qemu vm of its own, since VirtualBox on the host needs root and refuses to run beside KVM.
- Rootfs by block projection (§3.9) from `hull export`'s hosted form; the agent over a UART, not a seed ISO; ports and `hull ssh` over qemu's wire; volumes by mainline's vboxsf.

#### virtualbox-pc

A PC of its own media under VirtualBox in an outer qemu vm (`engine/pc.c`, `cli/vbox_host.c`) -- the holder's word, 2026-11-27, on 11.10's Windows: for a Windows guest's Direct3D by its Guest Additions' driver, which qemu does not give. Chosen by `(backend virtualbox)` with media.

- **Media** are files in folders shared into the outer vm: VDI, VMDK, VHD; raw via a VMDK flat-extent descriptor; **qcow2 refused**, naming `qemu-img convert -O vdi` (VirtualBox fails on qemu's version 3).
- **Collections** (`dir:`, `tar:`, `pack:`, since 2026-11-29): reassembled at each start into a named file in the cache (VirtualBox reaches media only as files in a share), written back under `(mutable direct)` at the guest's own power-off. `(size …)` grows it.
- **Hardware:** IDE (`pc`) or SATA (`q35`), floppy, USB stick on xHCI, `--hostiocache on`; overlay is VirtualBox's immutable disk. Memory, CPUs, BIOS or EFI, TPM 2.0, `(firmware uefi-secure)` (Microsoft's keys, Oracle's PK); NIC e1000, PCnet or virtio; VMSVGA, or `(vga vbox)` VBoxSVGA.
- **Network:** NAT or none, on 10.0.3.0/24 -- the default 10.0.2.0/24 is the outer vm's own, and replies could not leave. TCP ports relay from the machine's address into the outer vm, then `--natpf1`; **UDP refused**, no relay written.
- **Segments** (since 2026-11-29, Appendix D): a card each, frames by VirtualBox's UDP tunnel to `hull-agent tunnel` on the outer vm's loopback. Declared emulated; the guest sets its address.
  - Rejected: the tunnel through the outer vm's network (passt's `--no-map-gw` keeps it from the host's loopback, by design); VirtualBox bridged onto a tap (needs `vboxnetflt` in the outer vm).
- **COM1** is relayed to the run's output and input. The VM starts paused until the relay holds it, a UART nobody holds dropping a guest's first words. Console and `(ssh true)` door are qemu-pc's.
- **Stop** presses the ACPI button, with the guest's grace.
- **Guest Additions:** `hull virtualbox fetch` also takes `VBoxGuestAdditions_7.1.18.iso`, held to VirtualBox's SHA256SUMS (`engine/vbox.h`).
- **Screen, `(display local|window)`:** VirtualBox's own window -- the Oracle build has no VNC or RDP, those being the proprietary Extension Pack's -- fullscreen on Xorg in the outer vm, which gets the same `(display …)` and reaches hull-gui's Screen tab. X runs without screensaver or DPMS.
- **3D, `(tuning (pc (gpu virgl|venus)))`**, needing the screen: `--accelerate-3d on`, VirtualBox's DXVK on the outer vm's Vulkan, which gets the same `(gpu …)`.
- **`(boot_key N)`** counts from when VirtualBox reports the VM running.
- **Open:** a 3D machine's VirtualBoxVM has twice opened an error dialog and never started the VM, cause unknown. Since 2026-11-29 a window's VM must be running within two minutes or the run fails, quoting VirtualBox's own error lines.
- **`hull setup windows --virtualbox --drivers VIRTIO-WIN.iso ISO DIR`:** a VDI **installed by qemu-pc, run by virtualbox-pc** (2026-11-28), a nested install being several times slower.
  - The first logon installs the Additions and stages their drivers and NetKVM's. Staged is not bound, so a `hull drivers` task at every start installs them onto present devices and starts VBoxService.
  - `--drivers` is required: NetKVM drives `machine.conf`'s `(nic virtio)`; `(vga vbox)`, because the Additions' WDDM driver names VBoxSVGA alone.
  - Rejected: VirtualBox's e1000, for which Windows 11 has no driver; setup without `--drivers`, a Windows with no network; the answer on a VISO disc.

#### vmware

- Full-profile vm for Workstation/Fusion via `vmrun`/VIX; ESXi/vCenter is enterprise tier (Appendix I).
- Generated `.vmx` and VMDK by block projection, HGFS shares for volumes, agent by seed ISO.
- No live migration on desktop VMware (vMotion is vCenter's, the paid tier).

#### hyperv (reserved)

- The **Windows-host slot**: PowerShell/WMI, rootfs by VHDX block projection (§3.9/§3.13), volumes by SMB/Plan-9 shares, the agent over **Hyper-V sockets** (AF_HYPERV), so Appendix B ports with a transport swap.
- Reserved so Windows hosting lands as an engine, not a rewrite. Distinct from the "Windows containers" non-goal.

#### chroot

- The native rootless ns engine (§4.8), near-trivial, the reference plugin implementation.

#### dosbox and dosemu2 (class dos)

- **Class dos, the holder's choice, 2026-10-29:** under emu, DOSBox would declare qemu's vm defaults (q35, a bundled kernel) as honoured, which it cannot; dos has no defaults. `(backend dos)` or `(backend dosbox)`.
- **dosemu2**, asked by the holder the same day, is DOSBox's complement for §1's legacy aim: DOS code on the real CPU (KVM or vm86) and host directories natively, so business software, serial ports and printing run at host speed. DOSBox emulates the whole PC, sound and VGA, for games and timing-sensitive software. Which fits is the plan's to say from their declarations.
- Shared code in `engine/dos.c` (plan, machine directory, output, 127, stop, pause, signal, stats); each writes its own batch (`engine/dosbox.c`, `engine/dosemu.c`).
- **Mapping:** the directory is `C:`, in place; `command` the autoexec line; volumes drives, guest path `/d`..`/z`. The engine writes `HULL.BAT` into its own directory, `H:`: `SET` per env entry, `C:` and the workdir, the command with its DOS output to `H:\OUT.TXT`, its errorlevel to `H:\STATUS.TXT`. A reader hands `OUT.TXT` on as it grows. A command DOS cannot find ends 127.
  - DOSBox runs the command by `CALL` (its `COMMAND /C` returns no errorlevel) and writes the status by an `IF ERRORLEVEL` cascade. dosemu2 runs it by `COMMAND /C` (comcom64 sends no redirection into a `CALL`ed batch) and writes `S%ERRORLEVEL%`; its own exit codes are not the status.
  - A drive the emulator did not mount ends the run 125, naming it.
- **Limits, declared:** output is only what goes through DOS, not the screen nor a batch's own lines; `<`, `>`, `|`, `%` and quotes refused in command and env; a command line at most 126 characters; `ports`, `ssh` rejected. `cpus` not mapped, decided 2026-11-02: DOSBox's `cycles` is speed, not a count.
- **`(memory …)`** on DOSBox since 2026-11-02, `memsize` 1-63 MB; dosemu2 declares none.
- **`(mutable overlay)`**: a `cp -a` copy in the machine's directory, removed with it. A stored tree runs as `C:` via the planner's checkout under overlay.
- **`(media …)` cdrom** at the first free drive from `D:`. DOSBox: `dir:` by `mount -t cdrom`, `image:` ISO by `imgmount`, through its MSCDEX. dosemu2: `dir:` by `LREDIR -C`; images refused (it mounts none). The matrix resolves `media.dir`, `media.image`, `media.tar`, `media.pack` per engine.
  - **Disc TOC** (since 2026-10-30): a collection's `media.conf`, `(disc (volume "GAME") (tracks (track (number 2) (audio "tracks/02.ogg")) …))`. On DOSBox, `files/` is projected at start to a deterministic ISO9660 level 1 image (`engine/iso.c`) plus a cue sheet with the audio tracks. dosemu2 refuses a disc with audio (it plays no CD audio) and drops the label.
  - **The projector's structures are a situ description, the holder's word, 2026-10-30:** `engine/disc.situ`, C keeping only the layout situ does not describe. Both-byte-order numbers are two fields, the big-endian `[must_eq]` the little. Held to `engine/disc.vectors`, `engine/disc.refused.vectors` (`make vectors`) and `engine/disc.situ.map` (`make contract`).
  - **Quirks are refused**, not ignored, on both engines: neither reads a disc raw, and a protection check would fail rather than pass.
- **Floppy write-back on DOSBox** (since 2026-11-20): a `dir:` floppy is reassembled and `imgmount`ed; at a clean end, not under overlay, a changed image is taken apart and swapped into the collection by `renameat2(RENAME_EXCHANGE)`, kept as `COLLECTION.unsaved.img` if that fails. A killed run keeps nothing.
- **`(display window)`** (since 2026-11-02, a J.1 key): the frontend passes its `DISPLAY` and `XAUTHORITY` as `(screen …)` in the plan, the core's own being whoever started it. Refused without a `DISPLAY`. D-Bus and Mesa's shader cache are disabled so nothing lands in the machine's directory.
- **Process:** as the user, SDL dummy video and audio without a window, `HOME` the machine's directory, `no_new_privs`, own session, killed with the core.
- **dosemu2 constraints:** paths go in `lredir_paths` by `-I`, `realpath`ed, so none may hold a space; volumes may not be `/d`, `/e` or `/f` (its own drives); sound off; what it leaves under `.dosemu` is removed; a `C:\TMP` its autoexec made is removed if still empty.
- **dosemu2 build:** not packaged for Debian 13. Since 2026-11-18 (the holder: hull may run what it downloads), `make dosemu2` runs `tool/dosemu2_build.sh`, seven projects at pinned commits into `dosemu2-7e7f3da` in the user's cache, no package installed; the engine puts its `bin` first on `PATH`.
- **Not yet:** `(on_disconnect keep)`.

#### qemu-pc (class pc)

A whole PC whose system is its own -- old Windows, OS/2, a period Linux, anything a PC's firmware boots -- for §1's legacy aim. **A class of its own** for dos's reason: no agent runs inside, so exec, ssh, kernel, volumes, env and command are not its rows. `(backend pc)` (`engine/pc.c`).

  ```scheme
  (machine
    (backend pc)
    (source "media:cdrom")
    (mutable direct)
    (memory "64M")
    (display window)
    (network nat)
    (ports (port (host 8080) (guest 80)))
    (media
      (medium (type disk) (source "image:./c.img"))
      (medium (type cdrom) (source "dir:./setup-disc")))
    (tuning (pc (machine pc) (vga cirrus) (nic ne2k_pci) (accel tcg))))
  ```

- **Firmware:** SeaBIOS; `(tuning (pc (firmware uefi)))` OVMF; `(firmware uefi-secure)` Secure Boot with Microsoft's keys.
- **`source` names what boots:** `"media:cdrom"`, `"media:disk"`, `"media:floppy"` (the first of that type), so install-then-boot is a one-line change; or §3.13's `"image:./old.vmdk"`, format by its first bytes (raw, qcow2, vmdk, vhd, vhdx, vdi) rather than qemu's probing, which would take a raw disk for a container if its guest wrote such a header.
- **Writes follow `mutable`:** overlay (default) is qemu's snapshot; direct writes the image; a CD is read-only. Disks and sticks pass TRIM (`discard=unmap,detect-zeroes=unmap`, since 2026-11-19).
- **Collections:** a `dir:` one is reassembled, hash held (§3.10), on the machine's own thread into an unnamed `O_TMPFILE` under `$XDG_CACHE_HOME/hull` -- on disk for size, unnamed so a killed core leaves nothing. A failed hash ends the machine 125. `engine/media.c` takes one lock, its copy buffers being shared.
  - `(mutable direct)` on a disk or floppy collection **writes back** (since 2026-11-20, §3.13): at the guest's own power-off, `hull media import` into `COLLECTION.hull-new`, swapped by `renameat2(RENAME_EXCHANGE)`; kept as `COLLECTION.unsaved.img` on failure; a killed run's writes are lost. `tar:`/`pack:` refused under direct. `(size …)` serves it larger.
  - A CD collection may be a tree alone; audio tracks and sector quirks are not given.
- **Output** is COM1 as `hull run`'s stdout, qemu's stderr its stderr; nothing on disk. Guest power-off ends it 0. Pause by SIGSTOP.
- **Stop presses the power button** (since 2026-11-27): `system_powerdown`, the machine's `stop_grace` (declared; a minute where none is, since 2026-12-08), then TERM and KILL. Boards, PowerPC Macs, 86Box and a paused machine take TERM.
- **Network only where asked:** `pc`'s default is `none`, J.1's `nat`. `(network nat)` is qemu's user network with a card of `(tuning (pc (nic …)))`; `ne2k_pci` by default, what the oldest drivers know, `ne2k_isa` at `0x300` for a driver that cannot be told the PCI placement. Ports forward from the machine's §8.1 address (Goal 7). `(segments …)` too, the guest setting its own address.
- **Console bridge**, `hull exec -t ID -- console`: a stream joined to COM1, any other command refused. No exit status, sftp or forwarding; one at a time; output to a slow client dropped, not held against the guest.
- **ssh on pc and dos, the holder's direction, 2026-11-05:** ssh is the front door on the host's side, not installed in guests; `hull ssh` and `proxy-ssh` pass through the core and hull decides what is behind it. Anything in a guest is opt-in.
  - **Built, the door, `(ssh true)`:** the host's own OpenSSH, `sshd -i` per connection as the user with the machine's persistent host key and one `ForceCommand`, the console. No shell, sftp, forwarding or command. A host without OpenSSH is told to install it; a connector only for a host with no natural sshd. A port forwarded to guest 22 goes first, whole.
  - **Not built:** provisioning sshd into a guest; `(shell …)` (Windows `DefaultShell`); VGA text read-out; DOSBox's one-shot `ssh host CMD`. A system with no terminal (Classic Mac) is refused, VNC the way in.
- **Screen:** `(display window)`, qemu's SDL window on the run's display; `(display vnc)` on port 5900 of the machine's address, no password, usable under `hull -H`. `(tuning (pc (sound …)))`: `sb16`, `adlib`, `gus`, `es1370`, `ac97`, `hda`.
- **Windows 11's needs** (since 2026-11-12, asked by the holder via fmake): `(tuning (pc (cpu host)))` (`qemu64` lacks SSE4.2 and POPCNT; a choice, not a default); `(tpm true)`, swtpm, `tpm-crb` on q35; `(firmware uefi-secure)`; `(state DIR)` for variables and TPM; `e1000e`. `(boot_key N)` presses Enter each second for N seconds. A Windows guest's OpenSSH firewall rule admits Private only and qemu's network is Public: `Set-NetFirewallRule -Name OpenSSH-Server-In-TCP -Profile Any`.
- **USB stick**, `(medium (type usb) …)` (since 2026-11-18): `usb-storage`, `removable=on`, on its own xHCI, where Windows Setup looks for its answer.
- **`hull media change ID DRIVE [IMAGE]`** (since 2026-11-06): swap or eject a floppy or CD by QMP on an inherited socketpair. Under overlay a floppy goes in write-protected, qemu snapshotting only at start. Images only; not under `hull -H`. Rejected: a spec list cycled by a key; a hot-plugged floppy device.
- **`hull key`, `hull type`, `hull screenshot`** (since 2026-11-12; virtualbox-pc since 2026-11-28 by VBoxManage): qemu key names and chords; `type` as a US keyboard, refusing an unmappable character. Rejected: typing in the guest's layout, which hull cannot know; waiting for screen text, which needs OCR.
- **`hull snapshot ls|take|restore|delete`** (since 2026-11-27): qemu's internal snapshots in every qcow2 disk together (`cli/hull.c`), so the machine's folder stays its files. Of a stopped machine by FILE, of a running one by ID with memory (`savevm`), refused under overlay or paused. A non-qcow2 disk refused naming `qemu-img convert -O qcow2`.
- **`hull stop --save ID`** (since 2026-11-27): VirtualBox's Save State, a `hull-saved` snapshot then power-off; the next start resumes by `-loadvm` and deletes it. `hull snapshot delete FILE hull-saved` discards it; restoring another snapshot discards it; an export of a saved machine is refused.
- **An arm64 PC, `(arch arm64)`, since 2026-12-02** (`exec_arm_pc` in `engine/pc.c`): qemu's `virt` machine, `-cpu max` under TCG on an x86 host and `host` under KVM on an arm64 one; its UEFI EDK2's for qemu, Debian's AAVMF (`qemu-efi-aarch64`), the code read-only in the first flash chip and the variables the run's in the second -- `OVMF_VARS.fd` in the run's state as an x86 PC's, from AAVMF's empty store where `(state DIR)` holds none. Its parts are what an arm64 system drives with nothing added: a `virtio-gpu-pci` where it has a screen, a USB keyboard and tablet on an xHCI that carries its CDs and sticks as `usb-storage` too, its disks on NVMe (chosen as Windows on ARM drives it inbox, as it does no virtio disk; not yet tried with Windows), `virtio-net-pci`, and its PL011 the machine's output and console. UEFI has no `-boot order`: the drive the source names is first by `bootindex`. Refused, saying so: a floppy, a `(vga ...)`, 3D, sound, a TPM, secure boot, an Apple SMC, a host's cards, and a `(machine ...)` but `virt`. The matrix lets the pc class take a foreign arch its engine lists, as emu does; qemu-pc lists `arm64`, and the other pc engines none. Measured with Alpine 3.24's virt ISO for aarch64: UEFI started the USB CD, the kernel logged in on the serial port, `uname -m` aarch64 and `/sys/firmware/efi` there, the disk `nvme0n1`, and the framebuffer console by VNC (`make check-pc`).
- **Not yet:** a PC of riscv64 (OpenSBI and EDK2's RISC-V UEFI would be its firmware); bochs as a further engine of the class.

**Setup scripts** (`cli/setup.c`), unattended installs from the user's own media, asked by the holder "for retro systems and Windows/macOS":

- **`hull setup windows [--index N] [--user NAME] [--drivers VIRTIO-WIN.iso] ISO DIR`** (since 2026-11-18), refusing an existing DIR:

  | File | What it is |
  |---|---|
  | `answer.img` | a USB stick of FAT, mtools', with `autounattend.xml`, `hull-setup.ps1` and the user's public keys by their long names |
  | `answer/` | the same three files, 0700 |
  | `disk.qcow2` | the disk Windows goes on, 64 GiB, sparse |
  | `install.conf` | the disc booted with `(boot_key 30)`, the disk and the stick beside it; powers off when the first logon is done |
  | `machine.conf` | what was installed, from its disk, port 22 at 2222 of its address |
  | `password` | the account's, 0600, which the answer must carry for its automatic logon |

  - The answer wipes disk 0 for UEFI, installs edition `--index` (1), makes `--user` (`hull`) an administrator. The first logon's script installs OpenSSH Server, opens its rule to every profile, authorises the user's keys, sets automatic logon at every boot (since 2026-11-22, so a window shows the desktop and virtio-win's service can set a mode), and powers off. Both specs: q35, `(cpu host)`, `(tpm true)`, `(firmware uefi-secure)`, `(state "./")`, `e1000e`. BitLocker device encryption prevented, so the disk can be compacted.
  - Rejected for autologon: a flag to ask for it; the LSA secret Sysinternals' Autologon uses -- the password is in clear on the host anyway.
  - **`--drivers`** (since 2026-11-21, the holder's word: a desktop that follows the viewer's window): virtio-win's `viogpudo`, `vgpusrv` and `viogpuap` copied onto the stick, installed at first logon; `machine.conf` gets `(vga virtio)`. The window is followed once a user is logged on. **The install runs on the standard VGA with no second CD**; rejected: the disc as a second CD (it was in every hung install), `virtio-win-guest-tools.exe` (more than the screen needs).
  - **Open:** an intermittent hang at one of Setup's restarts, cause unseen; qemu's threads are named (`debug-threads=on`) and `make check-windows` ends an install whose disk is unwritten for 30 minutes, keeping the threads' states and the screen.
- **`hull setup freedos [--size MB] [--packages FD14LITE.img] BOOT DIR`** (since 2026-11-19): FreeDOS's installer has no unattended mode, so a copy of the boot floppy runs `FDISK /AUTO 1`, a warm boot, `FORMAT C: /V:FREEDOS /S /Z:seriously`, and powers off. `--packages` unpacks the Lite image's base packages on the host into `packages.img`, D:, XCOPYed onto C: with FreeDOS's `.LST` files.
- **`hull setup msdos [--size MB] FLOPPY DIR`** (since 2026-11-21): DOS's FDISK has no unattended mode before 9x, so hull writes the table: one active primary partition, 16 heads, 63 sectors, 2 to 504 MB (256), type 04h under 65536 sectors and 06h above -- not `(disk)`'s 0Eh, which no DOS before 7 reads -- with SYSLINUX's MBR. The user's own `FORMAT C: /S` runs from a copy of their floppy, then `HULLOFF.COM` powers off by APM. Not measured on MS-DOS 5-6.22 or PC DOS.
- **`hull setup reactos [--size MB] ISO DIR`** (since 2026-11-20): rewrites the CD's `unattend.inf` and `freeldr.ini` in place in `DIR/setup.iso`; FAT, so mtools reads the disk; log on COM1. Rejected: mastering a new ISO (needs El Torito, changes every byte); a second disc or floppy for the answer, which ReactOS does not read.
- **Not yet:** Windows 9x's `msbatch.inf`. macOS's is §9's.

#### 86box (class pc)

- Since 2026-11-14, the holder's word that hull may run what it fetches: `hull 86box fetch` (`cli/86box_fetch.c`, pins in `engine/86box.h`), 86Box 6.0's AppImage and its ROM set.
- The pc engine's second face, sharing plan, media, state, window and console, declaring only what it gives: `(tuning (86box (machine "NAME") (cpu "FAMILY") (video "CARD") (sound "CARD")))` in 86Box's names; `(memory …)` in KiB; floppies, IDE disks (63 sectors, 16 heads), a CD, all `image:` under direct; `(tuning (pc (state DIR)))` keeps the CMOS (`nvr/`), which a period BIOS stops for once.
- COM1 is output only, stdin `/dev/null` (a stdin pipe holds the machine at 0 Hz); keys go to the window. A board with no `video` does not run.
- **Not yet:** CDs measured; media change, keys and screenshots (qemu's monitor, refused; hull sends no XTEST keys to a shared display); overlay media.

#### Microcontroller boards (pc class on qemu)

- Since 2026-11-13, asked for hal9001's platforms: `(tuning (pc (machine BOARD)))` boots firmware from the `image:` source, its first UART the serial port.

  | Board | Emulator | Firmware | CPU |
  |---|---|---|---|
  | `arduino-uno`, `arduino-duemilanove`, `arduino-mega`, `arduino-mega-2560-v3` | `qemu-system-avr` | ELF, `-bios` | AVR |
  | `stm32vldiscovery`, `netduino2`, `netduinoplus2`, `olimex-stm32-h405`, `lm3s6965evb`, `lm3s811evb`, `microbit`, `mps2-an385`, `b-l475e-iot01a` | `qemu-system-arm` | ELF, `-kernel` | Cortex-M0, M3, M4 |
  | `at89c51ed2` | SDCC's `s51` (`ucsim_51`), where installed | Intel hex | 8052 core at 11.0592 MHz |
  | `esp32`; `esp32-devkitc`, `esp32-cam`, `heltec-wifi-lora-32` (V1), `ttgo-lora32` (4 MB); `heltec-wifi-lora-32-v2` (8 MB); `m5stack-core` (16 MB) | Espressif's `qemu-system-xtensa`, `hull esp fetch` | whole flash image | ESP32, Xtensa LX6 |
  | `esp32s3`; `esp32-s3-devkitc-1`, `heltec-wifi-lora-32-v3`, `xiao-esp32s3` (8 MB); `lilygo-t-display-s3` (16 MB) | the same | the same | ESP32-S3, Xtensa LX7 |
  | `esp32c3`, `esp32c5`, `esp32c6`, `esp32c61`, `esp32h2`, `esp32p4`; `esp32-c3-devkitm-1`, `xiao-esp32c3`, `xiao-esp32c6`, `esp32-h2-devkitm-1` (4 MB); `esp32-c6-devkitc-1` (8 MB); `esp32-p4-function-ev-board` (16 MB) | Espressif's `qemu-system-riscv32`, the same | the same | RISC-V |

- Refused at start: drives, screen, sound, memory, CPU, BIOS, TPM, state, boot key; a network except on boards with a card -- `lm3s6965evb` (`stellaris_enet`), `mps2-an385` (`lan9118`), every ESP32 (`open_eth`, `(network nat)` or one segment, not both).
- **ESP32s:** Espressif's fork, never taken from PATH: `hull esp fetch` (`cli/esp_fetch.c`, pins in `engine/esp.h`) into the user's cache, sha256-checked. The image is copied and padded with `0xff` to the board's flash size, the user's file never written; one with no bootloader magic is refused. The chip is emulated, not the board: no Bluetooth, no OLED.
- **`engine/esp-lora.patch`**, built by `make esp-qemu-lora`, named by `HULL_ESP_LORA_QEMU` in the core's environment:
  - `(tuning (pc (lora NAME)))`: an SX1276 (Heltec V1/V2, TTGO, `lilygo-t3-s3`) or SX1262 (`heltec-wifi-lora-32-v3`) on air NAME, the core's segment `lora-NAME`. Heard by matching frequency, SF, bandwidth, sync word, IQ; time on air kept; no range, collisions or loss; FSK not modelled.
  - ESP32 GPIO lines and interrupts, the S3's GPSPI2 (no DMA), and a fix to the fork's SPI receive, worth Espressif's hearing.
  - `(tuning (pc (nic wifi)))` on ESP32 and C3 boards (since 2026-11-14 and 2026-11-21, the holder's word): lcgamboa's emulation, an open AP inside qemu bridged to the NAT or segment; hull writes an efuse with the machine's MAC. **Not yet:** WPA; the S3's WiFi is not built.
  - Not added: `esp32h4` (UART0 not found), `esp32s2` (not in the fork), ESP8266 (nothing maintained emulates it). **Not yet:** the SSD1306 OLED; a fetched rather than built LoRa qemu.
- **MSP430 is not emulated:** qemu has no target and no simulator is installed.
- **Console** is 8-bit clean (since 2026-11-26, for fuzznet); `-t` is for a person, a program uses pipes or socat for a pty. `hull exec ID -- console 2` is qemu's second serial port, buffered in a socket until joined; s51 and PCs refuse it.
- **hull wakes qemu by QMP after each console write** (`wake_board`): qemu stops watching a UART that cannot yet take a byte, and a polling firmware never wakes it.
- **s51:** firmware linked as `firmware.ihx` (s51 loads hex only by `.ihx`, `.hex`, `.ihex` suffix, else silently nothing); its stderr discarded, its warnings landing inside the firmware's output.

#### Others admitted

- **Wine**, **user-mode Linux**, **wasm runtimes** -- same story, different capability subsets.

The section as it stood on 2026-12-01 -- the measurements, the faults that shaped it and the reasoning in full -- is in `doc/journal.md`, *§5.0 as it stood, 2026-12-01*.

### 5.1 The `ns` class — namespaces (default)

Wave one implements this class with the **docker adapter** (§5.0). The wave-two **native engine** is chroot (§4.8), crun, planned here, dropped 2026-11-30 (§11.10). As planned: crun under user namespaces; idmapped mounts for volume ownership sanity; cgroups v2 limits via systemd user-session delegation; pasta for networking. Startup in tens of milliseconds. Shared host kernel — the fast path for development and test work, and the engine that delivers the rootless promise natively.

### 5.2 The `vm` class — hardware-virtualized (reference engine: qemu)

The default `micro` profile:

- QEMU `-M microvm` (or cloud-hypervisor) with a **bundled minimal guest kernel** (virtio, virtiofs, vsock, overlayfs; built from a pinned LTS config, updated with Hull releases). Boot target: 100–300 ms. **Built 2026-11-07 on `(kernel hull)`** (§4.11).
- Rootfs: the composefs image — or the dir source — over virtiofs (plus `upper/` over a second share when `(mutable overlay)`), assembled by a ~200 KB static **guest agent** that is PID 1, mounts the root, applies the spec (env, workdir, uid), and exec's the workload.
- The agent speaks a small protocol over **vsock**: exec, logs/stdio streaming, stats, graceful stop. This is what makes `hull exec`/`hull logs` byte-for-byte identical UX across backends.
- **A screen, since 2026-11-13: `(display window)` and `(display vnc)` on vm and emu**, asked by the holder as "a high performance windowed or fullscreen display on each machine configured to have graphics", and then "We want the graphics you describe". The machine is given a virtio GPU, keyboard and tablet, `virtio-gpu-pci`, `virtio-keyboard-pci` and `virtio-tablet-pci`, the guest's own drivers -- `virtio_gpu` and `virtio_input` loaded by the initramfs where the kernel has them as modules -- shown by qemu's SDL window on the X display the run gave (`DISPLAY` and `XAUTHORITY` from the plan's `screen`, as a pc machine's), or by VNC at the machine's address, port 5900, which hull-gui's Screen already opens. A screen is PCI's, so such a machine is never a microvm; an s390x one is refused. **Measured** in `test/qemu_test.sh`: a vm with `(display vnc)` reading its own DRM output, `card0-Virtual-1`, as `connected`, and VNC answering `RFB 003.008` at its address; `(display window)` with no `DISPLAY` refused; and qemu's window found on a private Xvfb. **What follows, decided with the holder the same day:** hull-gui showing a machine's screen itself, near native, by qemu's `-display dbus` (its framebuffer shared, dmabuf where it can be) rather than a VNC client, windowed and fullscreen; 3D for Linux guests by `virtio-gpu-gl` with Venus, Vulkan forwarded to the host's driver, the card shared -- this host's qemu 10 has `venus=on` and `blob`, with virglrenderer and NVIDIA's 615 driver on an RTX 3060; and, for Windows, whose guests have no production 3D driver for virtio-gpu, a whole card given by VFIO as the one route to native 3D on a consumer card (NVIDIA vGPU and AMD MxGPU being datacenter cards', Intel's SR-IOV an integrated GPU's), with Looking Glass to show it where the host has a second GPU. macOS has no virtio-gpu 3D driver and NVIDIA none since High Sierra, and Apple's licence allows macOS guests only on Apple hardware. **With one GPU, asked by the holder 2026-11-14** ("no hardware with 2 gfx cards ... unless one of those laptops with dual intel/nvidia works"), three routes, none a second desktop card. **Single-GPU passthrough:** the host's only card given to Windows while it runs, the host's desktop stopped and its driver unbound first, given back after -- it works with the RTX 3060 here where its IOMMU group is clean, and costs the host its screen for the duration; the unbinding is root's, so it would be hull-root's (section 7) and is the holder's decision, not built. **A laptop with an Intel iGPU:** Intel's mediated vGPU gives a Windows guest the iGPU's 3D with Intel's own driver and the host keeps its screen -- GVT-g on Broadwell to Comet Lake (5th to 10th generation Core), SR-IOV from Tiger Lake on, the latter by an out-of-tree i915 build; hull would give the mediated device as it gives a PCI one. **The laptop's NVIDIA dGPU:** on a muxed laptop it has outputs of its own and is given as a desktop card is; on a muxless (Optimus) one it has none, so Windows renders on it and its frames are shown on the iGPU's screen by Looking Glass, and its video BIOS has to be supplied as a file, being in the laptop's ACPI tables rather than on the card. None is measured here: this host has no iGPU and one card.
- **3D for a Linux guest, since 2026-11-13: `(tuning (qemu (gpu 2d|virgl|venus)))`**, needing a screen (refused at plan without one). `virgl` gives `virtio-gpu-gl-pci`, the guest's OpenGL forwarded through virglrenderer to the host's GPU, shared; `venus` adds `venus=on,blob=on,hostmem=4G` and a memfd memory backend, Vulkan forwarded to the host's driver, near native. With 3D the window is `sdl,gl=on`, and VNC's frames are rendered by `egl-headless` on the host's render node and served by `-vnc`. The guest needs Mesa's virgl or Venus driver. **Measured** on the RTX 3060: a Debian 13 guest with Mesa reads its renderer as `virgl (NVIDIA GeForce RTX 3060/PCIe/SSE2)`. **Venus needs `/dev/udmabuf` read-write for the user**, which is the holder's to open: here it is `root:kvm 0660` with the user not in `kvm` (while `/dev/kvm` is `0666`), and without it the guest's `vkCreateInstance` fails `ERROR_OUT_OF_HOST_MEMORY` with qemu logging `ctrl 0x10c, error 0x1200`; so a start with `(gpu venus)` is refused naming the device, the `kvm` group and a udev rule. **And virglrenderer's render server, `virgl_render_server`**, which the library execs to run Venus: Debian ships it in `virgl-server`, which `libvirglrenderer1` does not pull in, and without it the failure is the same one -- measured 2026-11-23 with `/dev/udmabuf` opened to the user by the holder's ACL: the guest boots, its capsets name Venus (id 4), and still `RESOURCE_CREATE_BLOB` is answered `0x1200`, Mesa logs `failed to allocate/map ring shmem` and `vkCreateInstance` fails `ERROR_OUT_OF_HOST_MEMORY`. So the 2026-11-13 reading, which named `/dev/udmabuf` alone, had two causes behind one symptom, and a start is now refused naming whichever is missing (`hull_display_venus_refusal`, `engine/display.c`, shared by the vm and pc engines), the server looked for where virglrenderer looks: `RENDER_SERVER_EXEC_PATH`, else `/usr/libexec` (or `/usr/local/libexec`). **Venus measured, 2026-11-24**, the holder having installed `virgl-server` with `/dev/udmabuf` open to the user: a vm's Debian 13 guest with Mesa lists `Virtio-GPU Venus (NVIDIA GeForce RTX 3060)`, driver `venus`, Vulkan 1.3.269, beside Venus over llvmpipe and the guest's own llvmpipe; and a pc booted from the same tree exported bootable lists the same; nothing left running after either, and the host's desktop on the same GPU undisturbed. `make check-screen` holds both where the two needs are met, and the refusal naming the one missing where not. **VirtualBox's own 3D reaches the same GPU through hull, measured 2026-11-24** -- the one route to a Windows guest's Direct3D, since VirtualBox's Guest Additions carry a WDDM driver for its VMSVGA card where virtio-win carries none for virtio-gpu. VirtualBox has had 3D for years by a path of its own, unrelated to virgl: the guest's driver speaks VMware's SVGA3D protocol to the VMSVGA card, and VirtualBox renders it on its host, since 7.0 on Linux by `VBoxDxVk.so`, DXVK 2.3.1's Direct3D 11 over Vulkan (or `VBoxSVGA3D.so` over OpenGL); hull's virtualbox engine gave its machines `--graphicscontroller vboxvga`, 2D, as they have no screen. Measured by hand, a scratch build of the engine giving the inner machine `vmsvga --accelerate-3d on` and the outer vm a screen and `(gpu …)`: with `(gpu virgl)` VirtualBox's log reads `VMSVGA: Adapter … [llvmpipe (LLVM 19.1.7, 128 bits)]`, Vulkan being software there; with `(gpu venus)`, `VMSVGA: Adapter 1002:73df [Virtio-GPU Venus (NVIDIA GeForce RTX 3060)]`, Direct3D feature level 12_1, the inner Linux machine running as before and nothing left after. **What a Windows guest's 3D still needs** (open, not built): Windows on the virtualbox engine at all -- the pc class runs on qemu, and the virtualbox engine boots hull's own hosted exports only -- then VirtualBox's Guest Additions (its `VBoxGuestAdditions_7.1.18.iso`, pinned and fetched as the package is) installed by `hull setup windows`, and a screen the user can see, VirtualBox's VRDE or hull-gui's. The host's half is proven; the guest's half is the work. **And qemu's children are ended with it:** Venus's render server, which qemu forks, was left spinning after its machine ended, one per run; the engine now kills every process in qemu's session while qemu is still a zombie, so its pid cannot have been reused -- none left after two runs. `make check-screen` (`test/screen_test.sh`) measures virgl's renderer, Venus or its refusal, the refusal without a screen, and nothing left behind. **A pc's 3D, since 2026-11-23: `(tuning (pc (gpu 2d|virgl|venus)))`**, the same on the pc class, so a whole Linux system -- one attached from VirtualBox's or VMware's own files (§3.13), or any disk with Mesa on it -- renders on the host's GPU. The card is `virtio-vga-gl` in place of `-vga`'s, a VGA card for the firmware and the boot loader with virtio-gpu's 3D behind it; Venus adds `venus=on,blob=on,hostmem=4G` and a shared memfd for the guest's memory, `(memory …)`'s or qemu's 128M. The displays are a vm's: `sdl,gl=on` in a window, `egl-headless` with `-vnc` by VNC, `dbus,gl=on` for hull-gui's `(display local)`. Refused, saying why: with no screen; beside a `(vga …)` other than `virtio`; Venus where `/dev/udmabuf` is not the user's or the render server is missing, at start, before anything is made. What qemu forks is ended with it as on a vm, the helper shared now (`hull_display_end_session`, `engine/display.c`). **Windows gets no 3D from it:** virtio-win carries no virgl driver, its `viogpu3d` being an unmerged pull request and a fork (Triton) that calls itself unstable, as of 2026-11; a Windows guest's 3D is a passed-through GPU (§4.13), which this host's one GPU, the desktop's, cannot be. **Measured** in `make check-screen`: the suite's Debian with Mesa, a probe its init, exported by `hull export --bootable` and booted as a pc under UEFI, reads `renderer: virgl (NVIDIA GeForce RTX 3060/PCIe/SSE2)` and leaves no qemu; the same disk on a 2D `(vga virtio)` reads `llvmpipe`, by hand; both refusals. **For that, a bootable export carries the screen's modules**, `virtio_gpu`, `virtio_input` and `evdev` with what they need, about 430 KiB compressed, each optional: an exported disk has a screen, and 3D, wherever it is booted on a virtio-vga.
- **A screen shown by hull-gui itself, since 2026-11-13: qemu's D-Bus display.** A vm or emu machine with a 2D `(display vnc)`, and a pc machine with `(display vnc)` (its monitor in the run directory, made for it now), runs `-display dbus,p2p=yes` beside its `-vnc`, with a QMP monitor at `display.qmp` in its directory, linked as `$XDG_RUNTIME_DIR/hull/display/ADDRESS` -- found by the address the GUI already shows, as VNC is at `ADDRESS:5900`, so no frontend message changed. hull-gui's Screen (`gui/src/screen_window.cpp`) connects there, hands one end of a socket pair to qemu by `getfd` and `add_client`, speaks D-Bus on the other by GIO, and registers a listener on the first console that implements `Listener.Unix.Map`: qemu then shares its framebuffer as a memfd, mapped and painted with nothing copied. Keyboard (evdev codes from the native scan code) and mouse go back; the guest's hardware cursor, by `CursorDefine` and `MouseSet`, becomes the window's, hidden while the guest draws its own; the window's size, once a drag settles, is told by `SetUIInfo` and becomes the guest's preferred mode, so a desktop in it follows the window as VirtualBox's does; Ctrl+Alt+Enter, VMware's chord, toggles fullscreen. A machine elsewhere, or one without the link, still gets a VNC client. **Rejected:** QtDBus, which cannot make a peer connection over an existing socket; a frontend message carrying descriptors, which `hull -H` over ssh could not carry anyway. **Found:** qemu runs in a user namespace mapping 0 to the user, so GDBus's default EXTERNAL identity, uid 1000, is refused; `G_DBUS_CONNECTION_FLAGS_CROSS_NAMESPACE` sends an empty one and qemu takes the socket's credentials. **A 3D screen in hull-gui is `(display local)`**, because `dbus,gl=on` excludes VNC ("Display vnc is incompatible with the GL context", measured): the screen for this host's hull-gui only, no VNC, `-display dbus,p2p=yes` and with `(gpu virgl|venus)` `gl=on`, so qemu renders the guest's frames on the host's GPU and hands each over as a dmabuf (`ScanoutDMABUF`). The window imports it by `EGL_EXT_image_dma_buf_import` into a GL view (`gui/src/dmabuf_view.cpp`) and draws it as a texture, the frame never leaving the GPU, answering `UpdateDMABUF` only once drawn, when qemu may render into the buffer again; hull-gui asks xcb for EGL (`QT_XCB_GL_INTEGRATION=xcb_egl`) for it. This host's NVIDIA EGL has both the export qemu uses and the import. An engine without it (dosbox) rejects `display.local`. hull-gui's New Machine offers both: a Screen of none, in hull-gui, by VNC or qemu's window, and 3D of none, virgl or Venus, 3D refused without a screen. **Measured:** a `(display local)` vm with `(gpu virgl)` hands a GUI client a dmabuf and answers no VNC; the GL view's drawing is not measured by a suite, an offscreen Qt having no EGL, and wants a look on the holder's desktop. **Also found:** a screen's keyboard and tablet had no `/dev/input/event` node in a Debian guest, whose kernel builds `evdev` as a module; the initramfs loads `?evdev` with a screen now, and a key typed in the window is read by the guest. `make check-screen` measures a frame through a plain GIO client and through the window, shared rather than copied, the typed key, the window's new size as the guest's preferred mode (`/sys/class/drm/card0-Virtual-1/modes`), and the link gone with the machine; `make check-pc` the frame and the link for a pc.
- **Sound for a vm with a screen, since 2026-11-14: `(tuning (qemu (sound virtio)))`**, for the games the holder's 3D question was about: qemu's `virtio-sound-pci`, the guest's `virtio_snd` (Linux 5.13 on) loaded by the initramfs. **Not Intel HD Audio, measured:** a Debian 13 guest on q35 found no codec behind qemu's `intel-hda` or `ich9-intel-hda` with `hda-duplex` ("Cannot probe codecs, giving up"), where virtio-sound came up as `virtio-snd - VirtIO SoundCard` at once. It is heard where the screen is shown here, `(display window)` or `(display local)`, and played to nothing by VNC, as a pc machine's card is; a pc's under `(display local)` is heard now too. **Where it is heard is chosen, not tried:** qemu will not start on an audio backend that cannot open (measured: `SDL failed to initialize audio subsystem`, and qemu gone), so `hull_audio_backend()` (`engine/display.c`) takes PipeWire's socket or PulseAudio's in the user's runtime directory, else an ALSA playback node the user may open, else none -- this host has no sound server running and its user is in `audio`, so ALSA. Refused without a screen. hull-gui's New Machine offers Sound, writing a pc's `(sound hda)` and a vm's `(sound virtio)`. **Measured** in `make check-screen`: the guest of a `(display vnc)` machine with `(sound virtio)` lists its card. What it plays is not measured, a suite having no ears and the host's ALSA being the holder's speakers.
- Ports: host-side forwarders mapped from the same `ports` spec onto the machine's stable ingress address (§8.1).
- `(kernel image)` lets an image ship its own kernel at a well-known path for kernel-dependent workloads.

The `full` profile boots a standard QEMU machine type instead — full distro init, custom kernels/modules, PCI/USB passthrough, optional GUI. Startup in seconds; the matrix makes the cost visible. The **virtualbox** and **vmware** engines (§5.0) implement this class in full-profile form only, via the block-projection path (§3.9) — same class contract, their own matrix deltas. If VirtualBox's API drag ever exceeds its value it is the first engine to cut — the spec doesn't change either way.

### 5.3 The `emu` class — software emulation (qemu, accel=tcg)

The same driver as `vm` with hardware acceleration removed — same profiles, same kernel strategy, same virtiofs shares, same guest agent, same vsock control plane (with a virtio-serial fallback where vhost-vsock isn't available). Two reasons it exists:

- **No KVM:** locked-down hosts, nested environments, CI runners without /dev/kvm. The spec runs unchanged, just slower.
- **Foreign architecture:** set `(arch arm64)` (or riscv64, …) and the machine boots a foreign-arch kernel and rootfs on any host. Combined with dir sources this means: put an ARM rootfs in a directory, run it on your x86 laptop, switch it to `(backend vm)` unchanged when you're on ARM hardware.

Cost is honesty-first: TCG runs roughly 5–20× slower than native and the matrix says so. A middle path for foreign-arch *processes* (not kernels) is `ns` with `(binfmt true)` — qemu-user under binfmt_misc, faster than full-system emulation, flagged `emulated` in the matrix because syscall emulation has edge cases.

- **An x86_64 guest under TCG gets `max` less AVX, AVX2, FMA, F16C, AVX-VNNI and the VEX forms of VAES and VPCLMULQDQ, unless its libc needs x86-64-v3 or v4, since 2026-12-03** (`engine/qemu.c`, `X86_MAX_LESS_AVX`). qemu's TCG reads the whole operand of VMASKMOVPS/PD and VPMASKMOVD/Q before masking, so a masked load whose masked-out lanes cross into an unmapped page faults where hardware does not (§5.4, a report for qemu drafted, §11 item 10), and Qt's AVX2 blending makes such loads: Debian's `libQt6Gui.so.6` has 8. Measured in emu with Debian's Qt 6.8.2, drawing a half-transparent ARGB32 image whose last row ends at a page's end: under `max` it segfaults, under `max` less AVX it draws. A guest whose libc carries the GNU property "x86 ISA needed: x86-64-v3" (RHEL 10, CentOS Stream 10) keeps `max`, which it needs to start; the engine reads that note from the libc of a `dir:` tree, resolved within it, or of a stored image, found through its manifest -- both measured with a root marked v3, which kept AVX2 and crashed in Qt as `max` does. An unreadable libc counts as not needing it.
  - Rejected: `max` less AVX2 alone, which Qt answered with a SIGILL (its dispatch reached AVX2 code); a named model such as Westmere, which would take away what `max` has beyond it for every guest; and naming the AVX-512 features, which TCG does not have. The names removed are ones every qemu since 6.0 knows, since qemu refuses a feature name it does not.
  - The pc engine: its x86 default CPU is `qemu64`, without AVX, and since 2026-12-03 a `(tuning (pc (cpu host)))` under TCG is the same `max` less AVX (`engine/tcg.h`), a disk image's libc not being read; `(cpu skylake)` under TCG is `Skylake-Client` less the same AVX family, the model's name kept for a system that checks it (Windows 11 needs SSE4.2 and POPCNT, not AVX2); `(cpu max)` is `max` itself, for a system that needs AVX2 -- which is also what an imported VMware or VirtualBox machine is written with.


### 5.4 The `mobile` class — phones and tablets (Android)

**Asked by the holder 2026-12-01:** Android emulated "so everything can be fully simulated including gfx, touch, security chips, make it work similar to actual mobiles". The workspace's own Android apps are what it tests first: the same machine file, a phone instead of a PC.

**A standing goal, the holder's, 2026-12-10: as long as testing Android software needs a phone, hull has work to do.** What an app's tests still go to a handset for, and the way at each:

| Needs a phone for | Why | The way |
|---|---|---|
| Samsung's One UI | closed, and no image of it for an emulator; its firmware is for one SoC, whose GPU, modem and secure world nothing models, and is signed to the device | the handset itself as a machine (`phone:SERIAL`, below), the same file run on it, by `--phone SERIAL`, and on an emulated phone; research: its system partitions over arm64 Cuttlefish's vendor ones, whose licence is the holder's to judge |
| A vendor's GPU driver | Adreno's and Xclipse's faults are their own | the handset; the emulated phone's GLES limits and extensions set to a handset's |
| Folding | built 2026-12-10, `(fold …)`: Android's posture and the screen an app is given | a handset for the hinge itself, and the two displays Samsung has where the emulator has one |
| The microphone's own sound | an emulated phone's hears silence, or by `(microphone tone)` a steady tone, since 2026-12-10, where it had none; what it plays is kept by `(speaker …)` | a file heard by it wants another sound card: the emulator's virtio one stops half a second into any recording, its driver in the phone saying `pcm_readi failed`, I/O error, whether the WAV driver or gRPC's `injectAudio` sends the sound (both measured that day, 37.3, API 36); the Intel card it has instead has no driver in the image |
| A vendor's background limits | an app killed or held back where Android's own would not | Doze, standby buckets and a process's end asked of the emulated phone in a test's steps |
| What nobody has listed | -- | one test on both, and their differences read |

**A class of its own**, for dos's and pc's reason: a phone shares almost none of the Linux classes' rows. It has no hull agent, so no `hull exec` through vsock, no volumes by virtiofs, no kernel of hull's. What it has instead is a device: adb for a shell, files and ports; a touch screen; sensors; radios; a security chip. `(backend mobile)` names the class; its engines are below.

| Want | How a mobile machine gives it |
|---|---|
| A command and its exit status | `adb shell`, its output the run's, its status the run's end |
| Files in and out | `(volumes …)` as copies, not shares: pushed in by `adb push` once Android has booted; a `rw` volume's guest pulled back over its host by `adb pull` when the command ends; nothing deleted on either side |
| Ports | TCP at the machine's §8.1 address (Goal 7), relayed by the engine to `adb forward`'s port into the phone once it has booted; UDP refused, adb forwarding none |
| The screen and touch | the emulator's own window under `(display window)`; and in hull-gui's Screen tab, the emulator's `-share-vid` frame read from shared memory through the engine's `hull/phone/ADDRESS` link, a click a tap, a drag a swipe and a key typed the phone's by `hull exec ID -- input` -- text by `input text`, Enter, Backspace, Tab, the arrows and Escape (Back) by `input keyevent`, sent one at a time so they arrive in order |
| A command into the running phone | `hull exec ID -- CMD`, by adb shell: its output, stdin and status; a touch is the phone's own `input tap X Y`, `input swipe` |
| Its adb, for a project's own tools (Goal 7) | the phone's adb at its §8.1 address, port 5555, once it has booted: `adb connect ADDRESS:5555`, then `make android-install ANDROID_SERIAL=ADDRESS:5555` -- the serial stable with the machine's name, whatever engine. The emulator's adb port takes more than one adb server (measured 2026-12-02: hull's and a second both reached it), so the door relays to it; Cuttlefish's goes through the relay into its namespace. A port of the user's own on 5555 takes the place; one taken is said and the phone runs without it |
| Its screen's shape | `(tuning (mobile (width W) (height H) (density DPI)))`, the emulator's `hw.lcd.*` and launch_cvd's `--x_res`, `--y_res`, `--dpi`: a project's store AVD is 1080x1920 at 420, where a phone of hull's own is 1080x2400 (the emulator) or 720x1280 at 320 (Cuttlefish) |
| A shell in it (Goal 7) | `hull exec -t ID -- CMD` and `hull ssh ID`: adb's `shell -t`, adb run on a terminal of the engine's -- its controlling one, so the phone's shell is given a terminal of the size asked and told of a change of it (`resize`); before 2026-12-02 the `-t` was dropped and the shell said `not a tty` |
| Sensors, battery, GPS, SMS, calls, fingerprint | `hull exec ID -- emu ...`, the emulator's console by `adb emu`: `emu sensor set acceleration 0:9.81:0`, `emu power capacity 42`, `emu geo fix LON LAT`, `emu sms send NUMBER TEXT`, `emu gsm call NUMBER`, `emu finger touch 1` |
| A security chip | KeyMint and Gatekeeper: software on the emulator; on Cuttlefish, KeyMint, Gatekeeper and the OEM lock on the TPM 2.0 its `secure_env` simulates |

**Engines, decided 2026-12-01 from a survey of the field** (the survey and its sources: `doc/journal.md`):

| Engine | What it is | For | State |
|---|---|---|---|
| `android-emulator` | Google's emulator, qemu's ranchu fork, the user's own SDK | rootless today: `/dev/kvm` only; touch, multi-touch, sensors, battery, GPS, SMS, calls, fingerprint, foldables, netsim's Wi-Fi and Bluetooth, all by its gRPC and console | the first |
| `cuttlefish` | AOSP's virtual device, Apache-2.0 host tools, AOSP images | the security stack: KeyMint, Gatekeeper and the OEM lock on a simulated TPM 2.0 (`secure_env`, ms-tpm-20-ref), AVB; GNSS, Wi-Fi, NFC | the second, rootless, since 2026-12-01; its screen by VNC |

- **Cuttlefish without root, measured 2026-12-01** (the holder's word that day: "do the cuttlefish download and test the security chip"): `aosp-android-latest-release` build 16968706, `aosp_cf_x86_64_only_phone-userdebug`, its image zip (1.16 GB) and `cvd-host_package.tar.gz` (0.90 GB) from ci.android.com into `~/.cache/hull/cuttlefish-16968706`; `aosp-main`'s public builds stopped in March 2025 and their artifacts are gone. `launch_cvd` runs as the user, with no `cuttlefish-base` and no bridges, in a user and mount namespace of its own holding three things the root-installed package would: an overlay on `/usr/lib` adding `cuttlefish-common/bin/capability_query.py` (Google's own 38-line script, which `assemble_cvd` asks and otherwise calls every VM manager "not supported"), an `/etc/group` naming `cvdnetwork` as the user's own group (it chowns files to it), and an inner user namespace mapping back to the user. Flags: `--vm_manager=qemu_cli` (the host package's own qemu; crosvm is "not supported" without the package), `--start_webrtc=false`, `--report_anonymous_usage_stats=n`. **The CPU it needs:** MOVBE. On a host without it (this one, a Xeon X5675 of 2010) Android's `init` traps on MOVBE under KVM and the device boot-loops between its A and B slots. ~~Current builds are x86-64-v3~~ -- corrected 2026-12-02: the builds' variant is `silvermont` (`dalvik.vm.isa.x86_64.variant`, read from their `build.prop-vendor` on ci.android.com, Android 17's 16968706 and Android 14's 17088453 alike: SSE4.2, POPCNT, MOVBE, no AVX), and MOVBE is one instruction KVM emulates on a #UD. So the engine runs KVM wherever `/dev/kvm` is open and, on a host without MOVBE, tells the guest it has it -- `-cpu host,+movbe,x-force-features=on`, the last because qemu otherwise drops a feature the host lacks. Measured that day on the X5675: Android 17 booted under KVM with no trap in the kernel log, one slot attempt, and an app installed in 10.4 s against 123 s under TCG. `(tuning (mobile (accel tcg)))` keeps qemu's TCG, its CPU `max` less AVX since 2026-12-03 as emu's is (§5.3: all of `max` breaks Qt's AVX2 blending); a build compiled for x86-64-v3 is served by neither path on a CPU without AVX2; the qemu wrapper bound over the package's in the namespace makes either change. anti-avx, asked after that day as a way to the speed, does not apply: it rewrites a Windows PE binary's AVX into SSE, and the code here is Android's own ELF userspace with no AVX in it. **What emulating MOVBE costs, and whether to remove it instead** (the holder's questions, 2026-12-03, measured on the X5675): an emulated MOVBE takes 3.0–3.8 µs against 0.6 ns for `mov` and `bswap`, and 200,000 of them raised KVM's `insn_emulation` counter by 200,381 (read through qemu's QMP `query-stats`); that counter -- MOVBE and any other emulation together, so an upper bound -- ran at about 5,000 a second idle, 42,000 through three app starts and 20,000–28,000 through installs, i.e. at most 1.8 %, 15 % and 10 % of one vCPU of four. Static MOVBE sites in the guest: 53 in bionic's libc, 36 in libart, 968 in libhwui. Rejected, for at most a few per cent: rewriting the instructions anti-avx's way (an ELF rewriter over thousands of binaries in signed, dm-verity partitions, and ART compiles at run time to the CPUID it sees -- hide MOVBE and its precompiled code faults, show it and its new code uses it); and building the images from source, which is public (`device/google/cuttlefish`, `vsoc_x86_64*/BoardConfig.mk`'s `TARGET_ARCH_VARIANT := silvermont`, to be `x86_64`) but wants some 350 GB this host's /home has not (129 GB free) and most of a day. Both stay open to anyone who measures more than a few per cent. A streamed `adb install` of a 37 MB APK took 318 s and then 77 s soon after a boot, then 9, 4 and 2 s, with `--no-streaming` 2 s and a plain push 150 MB/s through the same door: Android's own work after boot, not the relay. **Terms:** `launch_cvd` prints "By using this Android Virtual Device, you agree to Google Terms of Service" (§11.10).
- **The security chip, measured 2026-12-01** on that phone. Left to itself `launch_cvd` gives `secure_env` `-keymint_impl=software -gatekeeper_impl=software -oemlock_impl=tpm`; with `--secure_hals=keymint,gatekeeper,oemlock` all three are `tpm`, and Android takes the `cf_remote` KeyMint and Gatekeeper APEXes that reach it, skipping the in-guest `nonsecure` ones. **Gatekeeper:** `locksettings set-pin 1234` enrolled, `verify --old 1234` passed, `9999` was refused, each call in `secure_env`'s log. **KeyMint:** `keystore_cli_v2 generate --seclevel=tee` made a key whose characteristics are the hardware's; it signed, verified, encrypted and decrypted. **That it is the TPM:** the TPM's non-volatile memory, `NVChip` in the instance's directory, was written by each generation (3 of 3) and by a signature, and left alone over each idle interval (3 of 3) and by keystore2's own reads (`list`, `exists`, `get-chars`, `delete`). **No key can be attested on this build.** Android 16 is `remote_provisioning.tee.rkp_only=1`, so an attested key's certificate comes only from Remote Key Provisioning, Google's `preprod-remoteprovisioning.googleapis.com`; offline the request ends `OUT_OF_KEYS_PENDING_INTERNET_CONNECTIVITY`, and with `rkp_only` cleared KeyMint has no factory key of its own, `ATTESTATION_KEYS_NOT_PROVISIONED`. Online, through hull's passt, RKPD reached the server ("Network request completed successfully") and then could not build the request it would send: the remotely provisioned component, which `secure_env`'s Rust TA serves, refused `RpcGenerateCertificateV2Request` with `HardwareNotYetAvailable, "HAL info not available"` -- with `keymint_impl=tpm` and with `software` alike. The guest's KeyMint HAL logs sending the TA its boot info and attestation IDs and never its HAL info (the OS version and patch levels), 18 minutes after boot as well, so this is Cuttlefish's, not timing and not hull's. Whether another build, or a boot under KVM, attests is unmeasured; a `(tuning (mobile (keymint ...)))` choice was written and taken out again, its only reason having been attestation under `software`.
- **The engine, since 2026-12-01** (`engine/android.c`, beside the emulator, sharing its adb half). `(source "cuttlefish:DIR")`, DIR the host package and the device's images unpacked together, as ci.android.com gives them; hull fetches none (§11.10). `launch_cvd` writes into DIR the first time -- it turns `super.img` and `userdata.img` from sparse images into raw ones in place -- so DIR is the user's, writable. Each run's machine directory is `cvd-PID-N` in `$XDG_CACHE_HOME/hull`, on disk: launch_cvd assembles a 17 GB `os_composite.img` for qemu in its working tree on every launch (crosvm's composite disk being crosvm's alone), 23 s here, and a 4 GB memory file the guest's size. The engine's first process makes a user, mount and network namespace of its own and puts in it what `cuttlefish-base` would: an overlay on `/usr/lib` adding hull's own `capability_query` (a sh script saying `capability_check qemu_cli vsock`), an `/etc/group` naming `cvdnetwork` the user's group, the three taps it asks for by name (`cvd-etap-NN`, `cvd-mtap-NN`, `cvd-wtap-NN`, persistent, the user's), and a wrapper bound over the package's qemu. Then an inner user namespace maps back to the user's own uid, and `launch_cvd --daemon=false` runs in the foreground. **Network:** a Cuttlefish phone's way out is its cellular data -- its ethernet is a restricted network Android's default request does not take (EthernetTracker holds `eth1` with no IP client), and its Wi-Fi's access point is OpenWrt, which only crosvm starts. The modem's data call takes its addresses from the mobile tap's: the engine gives `cvd-mtap-NN` the /30 Cuttlefish's own host package would, gateway `192.168.97.(4N-3)` with its broadcast (launch_cvd refuses a broadcast equal to the gateway and leaves the phone no data), and the wrapper swaps that tap for a `-netdev stream` to passt, run in the host's namespace for the one qemu as hull's vm engine does, told the phone's address and the gateway, which it maps to the host's loopback. `(network none)` leaves the taps leading nowhere. **adb:** launch_cvd's adb listens at `127.0.0.1:6519+N` inside the namespace; a helper there relays a unix socket in the machine directory to it -- a pathname socket crosses network namespaces -- and the engine relays a loopback port of its own to that socket, so its adb is `127.0.0.1:PORT`, connected each time round the boot loop. **The instance:** vsock is not namespaced and the guest takes CID N+2, so the engine takes an instance number by a file holding its pid under the runtime directory, and passes over a CID vhost-vsock says another guest holds. **The end:** `stop_cvd`, then TERM and KILL for whatever is still in the phone's network namespace -- launch_cvd, run_cvd, secure_env, qemu and the rest, which no process group holds together; pause and stats walk the same set. **The CPU:** under `(accel tcg)` or without `/dev/kvm` (since 2026-12-02; before, on any CPU without x86-64-v3) the wrapper turns `-accel kvm` into TCG and `-cpu host` into `max`, launch_cvd is told `--fail_fast=false` (its guest's boot check gave up on Bluetooth under TCG and stopped a boot that would finish), and the boot limit is an hour; the boot took 13 minutes here. **The screen:** the package's qemu has no D-Bus display (`-display help`: `none`, `egl-headless`), so not hull-gui's own Screen tab; launch_cvd gives it `-vnc 127.0.0.1:544` inside the namespace, with a virtio-gpu (720x1280) and a virtio mouse and keyboard, and the frame is Android's own whatever the GPU mode, measured 2026-12-01 under `guest_swiftshader` and `auto`. Under `(display vnc)` the wrapper moves it to `vnc.sock` in the machine directory and the engine serves it at the machine's address, port 5900, as every engine serves VNC; a key typed there reaches Android as its keyboard's. **Touch is not VNC's:** Android's input devices are a keyboard and a *QEMU Virtio Mouse*, a relative cursor, and no touchscreen -- Cuttlefish's comes by WebRTC, which hull does not start -- so a VNC drag is a mouse hover the lock screen ignores, measured on the desktop 2026-12-02. hull-gui's Screen tab therefore draws a phone's VNC frame and sends its clicks and drags as `input tap` and `input swipe`, the phone's own touchscreen events, as the emulator's view does (`phone_input`); measured on Xvfb, a click on the launcher's Phone icon opened the dialer. A virtio tablet the wrapper could add would still be a pointer, and qemu's virtio multitouch takes no VNC events, so neither was taken. **Its notice** -- launch_cvd's "By using this Android Virtual Device, you agree to Google Terms of Service" -- goes into the run's log once the phone boots. `make check-cuttlefish` runs it.
- **The class chooses by the source:** `(backend mobile)` with a `cuttlefish:` source runs on `cuttlefish`, an `android:` one on `android-emulator`. The registry keeps a class's default engine where it declares a field of the source's scheme, and otherwise takes the class's first engine that does (`plan/registry.c`).
- **Measured 2026-12-01:** emulator 37.1.11 booted the API 36 Google APIs x86_64 image headless in 49 s, rootless, from an AVD hull wrote itself in scratch -- a `config.ini` naming the system image -- with no `avdmanager`; `adb shell` carried a command's output and its exit status (7). The emulator registers with an adb server on port 5037 unless told another, which another program's adb on the host shares, so the engine runs its own server on a port of its own and names it to both.
- **The screen, measured 2026-12-01:** `(display window)` is the emulator's own window, its side panel (power, volume, rotate, back, home) included. **Not VNC:** the emulator's qemu serves VNC only with the guest rendering (`-gpu guest`), and the API 36 image cannot -- the emulator falls back to lavapipe and refuses `-vnc`. **hull-gui's Screen tab, since 2026-12-01, by `-share-vid`:** the emulator keeps its frame in `/dev/shm/videmulatorPORT` -- 24 bytes of header (width, height, 60, a count that moves with each frame, a time) and the screen as RGBA -- which the engine links as `hull/phone/ADDRESS` and removes by name at the end, a killed emulator leaving it. `gui/src/phone_view.cpp` maps it and redraws when the count moves; a click is `input tap`, a drag `input swipe` over its time. Rejected: the emulator's gRPC, a protobuf and gRPC dependency in the GUI for frames the file already gives.
- **What no engine gives, said rather than implied:** a Play Integrity *device* verdict (it needs a certified physical device, or Google's own emulator image under Google Play Games for PC), a hardware-rooted attestation chain (the emulator's and Cuttlefish's keys are test keys), and StrongBox. An app checking those sees an emulator.
- **arm64 phones on an x86 host:** the emulator refuses arm64 system images there; x86_64 Google APIs images translate an app's ARM code per process. **A whole arm64 Cuttlefish, since 2026-12-04:** `hull cuttlefish fetch arm64` (`sources.conf`'s `cuttlefish-arm64`, build 16968706's `aosp_cf_arm64_only_phone`, its x86_64 host package the x86_64 phone's byte for byte), and the engine reads `boot.img`'s kernel -- `HdrS` at 0x202 x86's, `ARMd` at 0x38 arm64's -- to wrap the package's `qemu-system-aarch64` instead, TCG on any host not arm64 (`(accel kvm)` refused, saying why), `launch_cvd` giving it `-cpu max` itself. Measured on the X5675: Android 17, ABI `arm64-v8a`, booted in about 17 minutes; the arm64-v8a APKs of bbq-predictor, beerssh, fuzzypickles and hydra installed, started (40-57 s) and drew, through the adb door -- the build a real phone runs, which the x86_64 phones cannot test; bbq-predictor's `:fetch` crash at exit came there too (its inbox told).
- **The newest Cuttlefish builds run only under `cvd`, measured 2026-12-04 with 17087704:** its `launch_cvd` reads its parent's `/proc/PID/exe` and hands over to a `cvd` program unless that parent is named `cvd` -- a program `cuttlefish-base` installs and the host package lacks -- and from inside a user namespace a parent outside it cannot be read at all (the capability check wants the same namespace or `CAP_SYS_PTRACE` in the parent's). So the engine starts `launch_cvd` as the child of hull itself, placed in the machine's directory as `cvd` (a hard link, or a copy), run there with its capabilities dropped and `--hull-cuttlefish-waiter`, which passes on signals and its status. That build then stopped further: its `cf_vhost_user_input` is a stub, "Migrated executable, use `launch_cvd` or `cvd create`. See go/cf-host-tool-mixing", so qemu waits forever on the input devices' vhost-user sockets. Its host tools expect `cuttlefish-base`'s own installation, which hull does not use -- **stay pinned, no `cuttlefish-base`, the holder's word 2026-12-04** -- so `sources.conf` pins builds whose package runs alone, 16968706's, and the engine refuses a stub build at once: `bin/cf_vhost_user_input` holding "Migrated executable" is refused naming the fetch, where it had hung until the boot limit.
- **Rejected:** Android-x86 / BlissOS on qemu-pc -- a PC that runs Android, with no sensors, no TEE, and an Android years behind; Waydroid -- a container on the host's kernel, not a phone.

**A phone that folds, and its sound, since 2026-12-10**, at hydra's asking (inbox 20261210T1402Z):

- **`(fold …)` writes a vertical hinge into the AVD,** flat as it boots. The console's `fold` gives Android its posture and stops there, headless: the display region is its window's to apply. So hull sets `wm size` with it, the outer screen's when closed and the AVD's own otherwise, which is what an app sees of folding: a new configuration. **Both screens as they are, since 2026-12-11:** the AVD's display is as wide and tall as the larger of the two, and the inner one's `wm size` is set as it boots where that is not the whole. A Fold3's outer screen, 832x2268, is taller than its inner, 1768x2208, and was refused, the advice being an inner one 60 pixels too tall.
- **hull-gui's Screen tab draws the folded screen alone:** the frame stays the AVD's whole display, the outer screen in its middle, so the engine leaves that one's size beside the frame's link while the phone is closed, and the tab draws that part and scales a click to its points.
- **`(microphone tone)`:** `androidboot.audio.tinyalsa.simulate_input`, the phone's sound driver making a tone of its own, for a test that sound arrives at all.
- **`-audio none`, not `-no-audio`:** an app finds a speaker and a microphone, and a recording runs in real time and is silent.
- **`(speaker PATH)` by `QEMU_AUDIO_DRV=wav`,** the variable: `-audio wav` tried PulseAudio's.

**A real phone, since 2026-12-10** (the holder that day: "We need to be able to test a Samsung phone also"): `(source "phone:SERIAL")` on `android-device` (`engine/android.c`, the adb half shared), SERIAL as `adb devices` has it, USB or `ADDRESS:PORT`, so a lab's tunnel too.

- **The user's own adb, server and key**, where the emulated phones have their own: a server holds a USB phone alone, and a key of hull's would be asked about on the phone at each run. PATH's adb first, one of another version ending the running server.
- **`(mutable direct)` has to be said:** the default, overlay, promises a machine thrown away, which a phone is not.
- **One file for both, `hull run --phone SERIAL`, since 2026-12-11** (`hull plan` too): the file is the emulated phone's, and for the run its source is the phone, `(mutable direct)`, which naming a phone on the command line is saying, with `tuning`, `memory` and `cpus` left out and said. Before it the two needed two files, an emulated phone's `(tuning …)` being refused on a real one and a real one's `(mutable direct)` wanting a state directory on an emulated one. A file with two phones is refused.
- **What one test on both said, 2026-12-11:** fuzzypickles' arm64 APK, pulled from the Fold3, started there and on `android:36/google_apis/x86_64`, which translates ARM code, given the same screen, text size, dark mode and buttons: both alive after 25 s, no crash, the same window, 1768x2208, sw674dp. Apart: a cold start of 0.5 s against 6.8 to 8.8, and a second configuration of the Fold3's, h793dp beside h841dp, 48 dp being a bar's height; Samsung's or Android 15's against 16 is not known. What is drawn and typing are not compared.
- **Held by one machine**, by `flock` on `hull/phone-lock/BOOT-ID` in the runtime directory, the phone's kernel's: on a cable and on Wi-Fi at once it has two names in adb. Its serial number would do for real phones and not for emulated ones, which may share one.
- **Nothing but the command is started or ended.** Not booted, unlocked, kept awake or cleaned. The command's pid is left in `/data/local/tmp` while it runs, as adb's end on the host is not the command's in the phone, and the run's end, stopped or not, ends its process group there, what it left in the background with it; forwards are removed. 25 starts and stops in a row left nothing.
- **Not by `adb tcpip`:** a USB phone has no door at its machine's address, port 5555, since opening one restarts its adbd.
- Measured on an emulated phone by its network name, in `make check-android`, and **by hand on a real one, the holder's Galaxy Z Fold3 (SM-F926B, Android 15, USB), 2026-12-10**: a command's output and status in 0.5 s, 5 MB in and a system APK out with their sha256s kept, a port, the second machine refused, the overlay refused, the Screen tab, and six stops leaving no process, file or forward. The same over Wi-Fi (`adb tcpip 5555`, then `phone:10.0.0.107:5555`): 5 MB in 0.3 s, a screenshot in 1.6 s. Opened, the picture is the inner screen's, 1768x2208, with nothing told to hull; and a click in the Screen tab is a touch in the phone's input log, which on One UI leaves out where. **Not tried:** an app's own tests on it, and Samsung's Remote Test Lab.
- **The picture is of the screen in use**, which only a real phone showed: a foldable has two displays, and `screencap` without `-d` warns that it takes the first it finds. hull asks Android for display 0's `uniqueId` and gives its number. `hull screenshot ID -` writes it to stdout, which is what the Screen tab reads, so the choice is made in one place.
- **Its screen in hull-gui's Screen tab** is its own, by `hull screenshot ID -`, the next asked for a fifth of a second after the last came, and only while the tab shows it: no frame of it is on this host, and a phone asked all day for pictures is a warm one. A click is `input tap` as on the others.
- **New offers the phones adb has,** after the emulated ones, so that none is what Enter takes, and writes `(mutable direct)` for one.
- A phone takes a name since the same day, as a PC does: refused, `hostname` had kept one out of every `(machines ...)`, an app's server beside it.

**The source**, `(source "android:API/TAG/ABI")`, kept between runs under `(mutable direct)` in `(tuning (mobile (state DIR)))`: a system image of the user's SDK, `android:36/google_apis/x86_64` being `system-images/android-36/google_apis/x86_64` under `$ANDROID_SDK_ROOT`, else `$ANDROID_HOME`, else `~/Android/Sdk`. hull writes the device (an AVD) into the machine's own directory, so nothing of the user's `~/.android` is touched, and its data goes with the machine unless kept.

**Fetching, the holder's decision of 2026-12-02** ("Download SDKs and images and keep the URLs and stuff in a config file"): `hull android fetch` and `hull cuttlefish fetch` (`cli/sources_fetch.c`) download the sets `sources.conf` names -- the SDK's emulator, platform-tools and the API 36 Google APIs x86_64 image; Cuttlefish build 16968706's host package and images -- into `~/.cache/hull/android-sdk` and `~/.cache/hull/cuttlefish-16968706`, each file held to the sha256 the file pins (measured that day; Google's repository gives SHA-1 alone), its members' names checked before the host's `unzip` or `tar` unpacks it, into a staging directory renamed into place once whole, with a record of the sha256s a second fetch finds and stops at. `sources.conf` is in the tree and compiled in; a set of the same name in `~/.config/hull/sources.conf` takes its place, so a user's file holds only what they changed. The android-emulator engine finds the fetched SDK after `$ANDROID_SDK_ROOT`, `$ANDROID_HOME` and `~/Android/Sdk`, and of those holding an emulator takes the first with the image asked for. Fetching the SDK's packages is accepting the Android SDK License Agreement, and using a Cuttlefish device agreeing to Google's Terms of Service, both said in `sources.conf`; the second also in the run's log as the phone starts. **Other Androids, since 2026-12-11: `hull android fetch 35` and `29`,** the versions of the phones in use, the Fold3's and the Note 9's: sets that say `(within "android")`, so each unpacks into that set's SDK, fetched first where it is missing, and its one emulator runs them all.

**An app installed by hull alone, since 2026-12-05:** `hull exec ID -- pm install -r -g -S SIZE < app.apk`. exec's stdin is binary-safe (a system APK read out by `exec cat` matched its sha256 in the phone, and went back in with `Success`; check-android holds both), so no adb and no address are needed; bbq-predictor's 28 MB APK took 47 s on the emulator, and a file that is not an APK comes back as `Failure [INSTALL_PARSE_FAILED_NOT_APK ...]` and exit 1. hull-gui's Install App is this command; measured by hand through it on the emulator the same day. **`hull screenshot ID FILE` takes a phone's screen too**, by `hull exec ID -- screencap -p` into the file, held to a PNG's magic (removed and said otherwise); hull-gui's Take Screenshot (F12) is offered for a running phone as for a pc. check-android holds both.

**The workspace's apps on hull's phones, against the emulator they were developed on (measured 2026-12-02).** The five Android apps -- bbq-predictor, beerssh, fuzzypickles, hydra, snurra, each tree's x86_64 debug APK -- each installed with `install -r -g`, started by its launcher activity, then after 25 s (90 s on Cuttlefish) checked as alive, its logcat searched for `FATAL EXCEPTION`, `Fatal signal` and an ANR of its own, and its screen captured, all through the adb door:

| Phone | Install | Start (`am start -W`) | Alive, no crash | Notes |
|---|---|---|---|---|
| `store` AVD, a copy, API 34, the user's SDK | 5/5 | 2.7–5.4 s | 5/5 | 1080x1920 at 420 |
| hull android-emulator, API 34 | 5/5 | 4.7–6.6 s | 5/5 | beerssh still drawing at 25 s, drawn by 40 s |
| hull android-emulator, API 36, the fetched SDK | 5/5 | 3–8 s | 5/5 | |
| hull cuttlefish, AOSP 16968706, TCG | 5/5, ~2 min each | ok, no time given | 5/5 | AOSP: no Google Play services |
| hull cuttlefish, the same, KVM with MOVBE emulated (2026-12-02) | 5/5, ~10 s each | 1.4–2.8 s | 5/5 alive; bbq-predictor's `:fetch` below | |

- **No app crashed anywhere, and no app behaved differently on a hull phone than on the AVD** beyond speed and screen shape. One behaviour is the apps' (Qt's) and appears on the AVD too: a second launch intent while the first activity finishes ends the process with `System.exit(0)` and starts it again.
- **What the comparison changed in hull**: a phone's screen shape is now the spec's (`(tuning (mobile (width ...) (height ...) (density ...)))`), since hull's 1080x2400 is not the store AVD's 1080x1920; and a throwaway phone comes up awake and past its swipe lock screen, since a Cuttlefish phone locked after a minute -- shorter than one install under TCG -- and every app then ran behind the lock screen.
- **So the apps can be tested on hull's phones** as on the AVD: `adb connect ADDRESS:5555`, then the trees' own `android-install`, `android-run` and screenshot targets with `ANDROID_SERIAL=ADDRESS:5555`. Not yet run that way: the targets themselves, which were reproduced here with the same adb commands rather than run in the app trees.
- **What a hull phone does not give**: Google Play services on Cuttlefish (an AOSP build); arm64-only apps (none here).
- **Under KVM the comparison found three more things** (2026-12-02/03):
  - *hull's*: the awake step lost to the clock screensaver -- kept on while charging, Android 17 starts its dream over the keyguard once idle, and the keyguard then stays though dismissed, the window manager showing it while SystemUI calls it gone; the step turns the screensaver off. And the adb door opened only after that step, seconds under TCG, so a caller that waited on `sys.boot_completed` found it refused; the door opens first now. The step then runs while the caller may already be at work, so a key typed in those first seconds can go to no window as focus leaves the keyguard (check-cuttlefish lost one in three runs, and now waits for the keyguard to go). That was not the whole of it: a key also went missing with the keyguard long gone (2026-12-04), dropped because hull's relay closed both directions when the client left and qemu's VNC server takes a hang-up before the bytes that came with it; the relay now half-closes, so qemu reads the key and then the end, and two runs after were clean.
  - *bbq-predictor's, reported to its inbox (20261202T2355Z)*: on Android 17 its `:fetch` process dies by SIGSEGV in ART's JIT thread pool at the `System.exit(0)` ending each fetch, 10 of 10; on the API 34 and 36 emulators the same exit has no signal. Exit-time teardown, not hull's: the same 4 of 4 under TCG (below), where KVM's MOVBE emulation plays no part.
  - *Under `(accel tcg)`, settled 2026-12-03*: with qemu's `max` CPU, bbq-predictor's main process crashed in Qt's raster blending, 4 of 4 starts with `-S`, at a `vpmaskmovd` (`libQt6Gui`, pc 0x61eaac, an AVX2 masked load) whose fault address was page-aligned -- qemu's TCG faulting on masked-out lanes in the next page, which hardware does not. Controls, a run each: `max` less AVX-512, the same crash; `max` less AVX2 and AVX-512, a SIGILL at the same place (Qt's dispatch reaching AVX2 code the CPU no longer has); `Westmere,+movbe`, the app ran clean and fetched four times. So TCG's CPU was `Westmere,+movbe`, and is since the same day `max` less AVX, the string emu uses (`engine/tcg.h`, `HULL_TCG_X86_CPU`): MOVBE is among what it keeps, and with it bbq-predictor ran clean and fetched 4 times of 4, in the second of two runs -- the first lost its system_server to a Bluetooth timeout of 10 s, TCG's slowness, as one run under `max` less AVX-512 had. The fault reproduces outside Android in qemu-user, every load form of VMASKMOVPS/PD and VPMASKMOVD/Q, an all-zero mask included; qemu master still reads the whole operand before masking (decode-new.c.inc's `WM,x`), where its masked stores go lane by lane -- a report for qemu is drafted (§11, item 10). The same `Westmere,+movbe` run also settled the bbq-predictor report's open half: its `:fetch` JIT crash came 4 of 4 there too, with qemu executing MOVBE itself, so it is not KVM's emulation.

---

## 6. Capability matrix (deep dive)

The matrix is data, not documentation: assembled at load time from each engine's capability declaration (§5.0 — core engines ship theirs built in, plugins publish their own), consulted at plan time, and printable via `hull plan --explain`. Every spec field maps, per backend, to one of:

- **native** — honored exactly;
- **emulated(cost)** — honored via a documented mechanism with a stated cost (e.g. vboxsf volume = slow I/O);
- **rejected(reason)** — plan fails with the reason and, where one exists, the suggested alternative.

| Spec field / feature | ns | vm | emu |
|---|---|---|---|
| `command`, `env`, `workdir` | native | native (agent) | native (agent) |
| `(source "dir:…")` (+ `(mutable direct)`) | native (idmapped bind) | native under passthrough; block projection rejects unless `writeback` (§3.9) | native under passthrough; same block rule |
| `ports` → stable ingress address (§8.1) | native (pasta) | emulated: host forwarder | emulated: host forwarder |
| `(ssh true)` / `hull ssh` | native | native | native |
| `volumes rw/ro` | native (idmapped bind) | native (virtiofs; vboxsf/HGFS on the virtualbox/vmware engines is slow) | native (virtiofs) |
| `cpus`, `memory` | native (cgroups; memory = ceiling) | native (hard allocation) | native (hard allocation; cpus = threads) |
| `readonly_root` | native | native | native |
| `arch` ≠ host | rejected → `emulated` with `(binfmt true)` (qemu-user) | rejected: KVM is same-arch → use emu | native (that's the point) |
| host networking, `(network host)` | native, **opt-in flag** | rejected: no shared netns → use `ports` | rejected: same |
| own network with NAT out, `(network nat)` or no key | native (pasta, since 2026-10-27) | native (passt) | native (passt) |
| a host bridge, `(network bridge)` | native with the core as root (a veth; hull0 or `(bridge NAME)`), since 2026-10-27 | native with the core as root (a tap), since 2026-10-27 | native with the core as root (a tap) |
| no network, `(network none)` | native (an empty netns, lo up) | native (no NIC) | native (no NIC) |
| device passthrough, `(devices …)` | native: chroot binds the node, docker by `--device` (§4.13) | native: USB, serial, parallel, and PCI by VFIO | native: the same, at TCG's cost |
| custom kernel / modules | rejected: shared host kernel | native (`kernel` key; `full` profile for distro kernels) | native |
| inotify on volumes | native | rejected-by-default: virtiofs event gaps → poll option offered | rejected-by-default: same |
| startup latency (informational) | ~10 ms | ~100–300 ms (micro), seconds (full) | seconds; workload 5–20× slower |
| kernel (informational) | the host's, shared | its own, on the CPU by KVM | its own, every instruction emulated |

Two rules keep this honest:

1. **No silent degradation.** If a field would behave *differently* (not just slower) on the selected backend, that's `rejected` unless the user opts in (`hull run --accept vm:inotify-poll`). Slower-but-identical is `emulated` and merely warned about once.
2. **The matrix is versioned with the binary** and covered by a conformance test suite: every `native`/`emulated` cell has an integration test that runs the same spec on that backend and asserts identical observable behavior (exit codes, file contents, port reachability, env, uid mapping). The matrix isn't a promise — it's a test manifest.

`hull check --backend vm` runs plan-only validation, so switchability can be enforced in CI: a project that must stay backend-portable adds one CI line per backend.

---

## 7. Privilege model

**Since 2026-10-29** this section is the privilege hull takes from the host, its one security property: no root daemon, no privileged socket, and one setuid helper only for root mode (below). It promises nothing about what a machine keeps in (§1, *What it is for*): the defaults keep a test from changing its host by accident, and are no wall against a program set on getting out.

**Decided 2026-10-15, by the holder: everything as the user, root only at the very end of the line** -- "docker is broken precisely because it needs root for everything". A design that reaches for root has not found the user's way; engines that inherit root from what they wrap declare it.

### What needs root (2026-10-22)

- **No user namespace can:** load a module, set a global sysctl or the clock, mount a block filesystem (only tmpfs, proc, binds, overlayfs since 5.11, FUSE), configure the host's network (passt does a machine's, §4.11), make a device node.
- **One setting by the host's owner, once:** user namespaces (AppArmor-restricted on Ubuntu 24.04); many uids (`/etc/subuid`, `/etc/subgid`, setuid `newuidmap`/`newgidmap`); ports below 1024 (`net.ipv4.ip_unprivileged_port_start`); ping (`net.ipv4.ping_group_range`); limits by delegated cgroup v2; `/dev/kvm` and `/dev/vhost-vsock` by group or udev; lingering for a service account.
- **Done:** a core without `XDG_RUNTIME_DIR` (§4.10), `hull doctor`, many uids, breakages said, packaging. ~~**Open:** limits without cgroup delegation~~ -- chroot declares `cpus` and `memory` since 2026-10-29 (1e410ec), a systemd scope's `CPUQuota` and `MemoryMax`; a vm's are qemu's `-smp` and `-m`.

A machine's root is the user, so a CI workspace stays cleanable; no daemon, a core per job, networking without root.

### Breakages said (2026-10-23)

- A chroot overlay machine given one uid for want of a subordinate range says once on stderr: `hull: one uid is mapped, the host giving this user no subordinate range: a chown to another of the machine's users fails, and apt-get wants -o APT::Sandbox::User=root; hull doctor gives the line that adds a range`. At run time, since `newuidmap`'s success is known only then.
- A vm port below the unprivileged start is refused before boot: `port 80 on ADDRESS: below 1024, the lowest a user may bind (net.ipv4.ip_unprivileged_port_start): give a host port of 1024 or more, or see hull doctor`.

### Many uids, owners kept -- holder, 2026-10-22

Over keeping no owners, since a postinst chowning to its package's user fails otherwise. Files on the user's disk stay the user's, so nothing needs a namespace to delete.

- **chroot machines and build steps map the subordinate range** (0 the user, 1 on the range); otherwise one uid. `(mutable direct)` keeps one uid. Writes of other owners land only in an overlay's tmpfs upper.
- Groups are dropped by the raw `setgroups` syscall and the init forks by `clone` (`bare_fork()`), glibc's versions hanging after a clone of the threaded core (2026-10-27). The core waits at most `START_LIMIT_MS`, 600 s, for an init, then kills it and fails the run.
- **Since 2026-10-31** `hull_map_many()` maps every further subuid/subgid line as itself (`funk:100:1` maps gid 100). chroot says the first owner in an overlay's layers it cannot map, with the line that would, since copy-up of it fails `EOVERFLOW`. Adding the line is the host owner's.
- **Build steps, holder 2026-10-23: strictly never on disk.** Rejected: steps in place under the store's `tmp/` with many uids, which leave files plain `rm` cannot clear if hull dies. Four parts:
  1. **`(export PATH)`**: after the workload, the init writes its merged root as `engine/tree.c`'s tar, owners as seen, one filesystem, xattrs kept; overlay machines only; a failure ends 125. On a vm since 2026-10-29, written host-side from qemu's namespaces, guest writes crossing 9p.
  2. **`hull commit --tar FILE REF`** (`hull_store_commit_tar`): uid 0 as `(owner root)`, others as A.3's ids, discards and `/tmp` dropped, a cut tar refused. Also takes `docker export` output with setuid bits and owners.
  3. **`(owners FILE)`**: uid, gid, path, NUL-ended, the uid followed by `,` and the file's capabilities in hex where it has some (since 2026-12-10), given before the workload; ones not given are counted and said. qemu too since 2026-10-25 (`engine/idmap.c`, §4.11); `hull run` of a stored image emits it. Limit: not under a directory setgid to an unmapped group.
  4. **A step**: `(mutable overlay)` on its parent's copy with its owners, exported, committed; its scratch not setgid. On chroot, vm and emu, and docker since 2026-10-31 (the user's uid as the commit's root), where what needs container root, `apt-get install`, is not offered -- root mode does not; chroot or vm runs it rootless.
- The materialized tree's `/` is 0755 (§110), so a mapped `_apt` can traverse it.
- **`hull pull` and `hull push` keep non-root owners** since 2026-10-23.
- **Not decided:** docker, whose containers are its daemon's.

### Without root

- **Loop mounts:** build images from a directory (`mkfs.ext4 -d`, `mksquashfs`, `systemd-repart --offline` …, §3.9), use FUSE (`fuse2fs`, `squashfuse` …), or a vm build step.
- **`hull doctor`** (`cli/doctor.c`, 2026-10-22) changes nothing: a line per check, first word `ok`, `missing`, `limited` or `absent`, gaps followed by `  fix (as root): …`; the settings above, overlay, `/dev/fuse`, the runtime dir, passt, qemu, docker and image tools. Status 1 only without user namespaces or a runtime dir, so CI can run it first.
- **Packaging, 2026-10-25:** `packaging/apparmor/hull.in`, `make install-apparmor`, grants `userns` to the hull binary only (`HULL_BIN`); unconfirmed on Ubuntu, this host being Debian. passt's profile is moot (§4.11). No `.deb`, as `install-nss`.
- **Limits without systemd** need the process started in a delegated cgroup (systemd's `user@.service`, or an init script). `pam_cgfs`, tried 2026-11-12 in a hull vm: Debian's line does nothing on v2; with `unified` it delegates a cgroup (§4.8) but no controllers. Rejected: `cgrulesengd`, a root daemon kept up.

### Root mode

**The holder, 2026-10-22:** "the dangerous full root mode like docker has. But we want to go to maximum lengths to ensure that users don't use it unless they really really have to." Tried as designed -- "let's try it for now and see if it flies" -- under §4.12; what proves too much is cut back, not worked around.

- **Not a key:** no `--privileged`, no `(root true)`. Offered only for a field every rootless engine refused, each named; enforced since 2026-11-01 by `plan/registry.c`'s `hull_registry_rootless`.
- **Not installed** but by `make install-root`; `hull engines` says whether it is, and setuid.
- **Host owner, user, run:** `/etc/hull/root.conf` lists user, plan hash, fields; each run accepts `hull run --accept root:SHA256`. No env or config accepts it.
- **Loud:** ROOT in `hull ps`, log and plan; every start, exec, stop in `/var/log/hull/root.log`, no run without its line. `(on_disconnect stop)` its default, `(on_disconnect keep)` refused before the helper is asked.
- **Scriptable:** `hull plan --root-hash`; another plan's token is status 77 with the needed hash and line. Nothing prompts.
- **Alternatives offered first:** the vm class, a `(security (allow …))` capability, a device on a vm, a volume.

**Holder, 2026-11-01:** a **setuid binary**, not a service; **all four kinds** grantable (capability outside the user namespace, host network, device node, host mount); **docker is root mode**, its root-only features through these gates alone.

**Built since 2026-11-01:**
- **`root/hull_root.c`**, setuid at `/usr/local/libexec/hull/hull-root` (`hull_engine.h`'s `HULL_ROOT_HELPER_PATH`): `start`, `exec`, `stop`, each logged and synced before granting; setuid it ignores the environment and refuses files not root's alone. 0 granted, 77 unlisted, 1 otherwise.
- **The hash** (`plan/matrix.c`): sha256 of the resolved machine, engine and class. The plan carries `(root (fields F ...) (hash sha256:HEX))`.
- **The core** (`core/core.c`) calls the helper before create, exec or dial, and stop; a stop still stops if the log fails.
- **docker:** `(security (allow CAP ...))` as container root; a record and gate against accident, not a boundary.
- **`(network bridge)`** by `hull-root bridge`, checking the hash from the plan's bytes, the PID and the bridge, the machine staying rootless; a root-run hull accepts it itself (`root:self`); hull0's DNS relay sockets handed back; a vm's non-persistent tap (2026-11-02) that vanishes with qemu.
- **`devices.root`** (`engine/rootmode.c`, 2026-11-12): nodes remade as the user's in `/run/hull-root/UID/NAME`; serial and parallel on qemu; not docker. Rejected: an idmapped devtmpfs bind (not offered by the kernel), a handed-in descriptor (useless to path-opening programs).
- Held by `make check-root`, `test/rootvm_test.sh`, inside a hull vm.

**Settled by the rootless-first rule:** docker's init, a container on the core's switch and a root build step are given rootless by chroot or vm, so root mode never offers them and docker refuses them. **Open:** a host mount (never for an image, which a vm mounts rootless, §3.7) and a capability outside any user namespace -- a rootful container, kept last.

### The model

- The resident component is the per-user core (§2). Adapter engines inherit the wrapped runtime's posture, declared in the matrix.
- ns: user namespaces, `no_new_privs`, no seccomp profile, capabilities additive by `(security (allow …))`, deliberately **no `--privileged`**; privileged work goes to the vm backend.
- vm/emu: a kernel of its own; vsock the agent's only control plane; only declared volumes visible.
- fs-verity objects and signed manifests (§3.5); per-registry policy in `~/.config/hull/policy.conf`.

The section as it stood on 2026-12-01 -- the measurements, the faults that shaped it and the reasoning in full -- is in `doc/journal.md`, *§7 as it stood, 2026-12-01*.

## 8. Networking

Default is user-mode networking everywhere: pasta (ns) and per-VM user-net/vhost (vm/emu), with the `ports` spec as the single source of truth. Machine-to-machine networking within a multi-machine file gets a shared user-net segment with DNS names matching machine names (compose semantics), implemented per backend but specified once. Anything fancier (macvlan, bridges) requires host privileges and is explicitly out of the rootless core — documented escape hatch, not a default.

### 8.1 Ingress identity — reaching machines identically

The contract: **how you get *into* a machine never depends on its backend.** Three layered mechanisms:

1. **Stable per-machine address.** Every machine gets a deterministic loopback IP (`127.107.x.y`, derived from the machine name — stable across restarts, rebuilds, *and backend switches*) plus a name in Hull's per-user stub resolver: `web.hull → 127.107.x.y`. Every declared port is forwarded from that IP to the machine by whichever plumbing the backend uses (pasta, user-net forwarder) — invisible at this layer. `psql -h db.hull` and `curl web.hull:8080` are byte-identical commands on ns, vm, and emu, and they keep working mid-project when a machine changes backend.
2. **SSH without thinking.** `hull ssh <machine>` always works: if the machine runs sshd it proxies to its port 22; if not, it falls back to an agent exec with a real PTY (ns: namespace enter; vm/emu: vsock exec) — same keystrokes either way. For native tooling — plain `ssh`, `scp`, `rsync`, IDE remote-development — `hull ssh-config` maintains a block in `~/.ssh/config`: `Host *.hull → ProxyCommand hull proxy-ssh %h`. After that, `ssh web.hull` works from anything that speaks SSH, on every backend. Critically, **host keys are machine state, not boot state**: Hull generates the host key at machine creation and injects it on every start, so switching ns → vm → emu never trips a known_hosts warning. The machine's SSH identity belongs to the machine, not to the backend.
3. **sshd provisioning.** `(ssh true)` makes Hull inject and supervise a minimal sshd (with your authorized_keys) through the same start path on all backends — so even a bare `dir:` rootfs with nothing installed is reachable over real SSH with one line of config.

## Built

Since 2026-10-20: item 1's address on docker and qemu, its name by NSS, and item 2 on every engine (`hull ssh`, §4.10). Item 3 on qemu since 2026-10-25, chroot 2026-10-26, a fetched dropbear for every engine since 2026-11-03.

- **`hull proxy-ssh HOST`** is a byte pipe to the machine's own port 22, declared or not (`.hull` and a final dot allowed): the engine ABI's `dial` op. qemu: the agent's `connect`. docker: a connect to the container's address, not the host's, whose own sshd would answer. chroot: the machine's address on `HULL_SSH_PORT` where `(ssh true)` put an sshd, else the machine's own loopback (the host's under `(network host)`). Nothing listening: 125, `port 22: Connection refused`. A signal resets a dialed stream.
- **`hull ssh-config`** writes `Host *.hull` / `ProxyCommand "/full/path/to/hull" proxy-ssh %h` between marker comments, just before the first `Host` or `Match`, so a user's `Host *` cannot take it first, else at the end. Re-run replaces it; `--remove` restores the file exactly. Mode kept; a new file 0600. A hull path holding `"`, `%` or `\` is refused.
- **`hull ssh`** uses the user's `ssh` over `hull proxy-ssh` as root where port 22 answers with a banner: with the machine's persistent key pinned in a `known_hosts` of its own where `(ssh true)` made one, else the user's own `known_hosts`. With no sshd or no ssh client it gives the agent exec shell.

### `web.hull`: an NSS module

Decided 2026-10-20 by the holder: another program's lookup reaches only the host's resolver, and every way to add to it needs root; the module needs root once (§7's root at the end of the line). Rejected: a resolved domain and `/etc/hosts` (root each time), `HOSTALIASES` and `LD_PRELOAD` (only programs started with them).

- Built from `nss/nss_hull.c` by `make nss` (not a bare `make`: a helper); `make install-nss` as root, then `hull` before `dns` on the hosts line of `/etc/nsswitch.conf`.
- **Reads** `hull/hosts` in the caller's runtime directory (`$XDG_RUNTIME_DIR` by `secure_getenv`, if absolute, else `/run/user/UID`, `/dev/shm/hull-UID`, `/tmp/hull-UID`, each only if the user's and 0700, §4.10): `ID ADDRESS` per machine, replaced whole by rename, written fresh by the core at start, removed as it goes. Another user's names are not answered.
- **Answers** names ending `.hull`, forward, and 127.107/16 in reverse; IPv4 only. Anything else falls to the next service.

### `(ssh true)`: the machine's sshd

- **The host key is machine state, since 2026-10-25:** ed25519 by the host's `ssh-keygen`, once, at `$XDG_DATA_HOME/hull/machines/<id>/host_key`, 0600, reused every run and engine; an ephemeral key per run where no data home is set.
- **The core writes the material** (host key, `authorized_keys` from every `.pub` in `~/.ssh`, `sshd_config`) into a per-run tmpfs, refusing a runtime directory that is not one, the key being private; plan key `(ssh_dir DIR)`. It is placed read-only at `/run/hull/ssh`, not with the secrets. sshd runs off channel 0, so its exit never ends the machine.
- **The image's own sshd is preferred** (holder, 2026-10-25). qemu: the agent starts it on 22; `agent/protocol.situ`'s `spec` takes `(secrets ...)` then `(ssh ...)`, the schema gating the wire. chroot: the mapped root cannot bind 22, so sshd binds `HULL_SSH_PORT` (2222) on the machine's own address; `0.0.0.0:2222` under NAT, pasta forwarding; refused with `(network none)`.
- **No sshd in the image: a fetched dropbear** (holder, 2026-11-03). `hull sshd fetch [--arch arm64]` (`cli/sshd_fetch.c`, pins in `engine/sshd.h`) puts eight Debian packages, sha256-pinned, into `$XDG_CACHE_HOME/hull/dropbear-VERSION/`: dropbear, its libraries and loader, and OpenSSH's `sftp-server`, which gives sftp, and scp since OpenSSH 9. Two paths in dropbear are rewritten (sftp-server to `/run/hull/sshd/sftp`, the interpreter to `/run/hull/sshd/ld.so`) and the result held to hull's own sha256 (§3.11). Mounted at `/run/hull/sshd`; `hull doctor` reports it.
- **`(ssh dropbear)`, since 2026-11-12,** chooses it over an image's own sshd; the hw and pc classes do not declare it. On chroot it runs downloaded binaries on the host's kernel as the user, a narrower trust than `hull pull`'s images (confirmed by the holder, 2026-11-09).
- **docker** always uses the fetched dropbear, as root's files under `/.hull-ssh`, with `CAP_SETGID` and `CAP_SETUID` in the bounding set only (the holder's word, 2026-11-03); the workload holds none. Rejected: logging in as the user, which would make docker unlike every other engine (goal 7). The image's own sshd is not used there: StrictModes refuses the core's material, the user's files. Refused there: `(mutable direct)`.
- **Refused at start, saying why:** no sshd and none fetched (naming `hull sshd fetch`); no root in `/etc/passwd`; a `/` group or others may write (`chmod go-w`).
- **An image's own OpenSSH on chroot, measured 2026-12-02** (Debian 12's 9.2, and the host's 10.0 with its `sshd-session`): it logs in under `(mutable overlay)`, its privilege separation dropping to its `sshd` user in the mapped subordinate range. Two faults kept every login out until then, both now the engine's: Debian's and Ubuntu's sshd want `/run/sshd`, which their boot makes and the machine's own `/run` lacked ("Missing privilege separation directory"), so the engine makes it; and OpenSSH re-executes itself by argv[0], which was the bare word `sshd` ("re-exec requires execution with an absolute path"), so the engine gives its path. cli_test logs in by the host's sshd, and fails with either taken away.
- **Under one uid** -- `(mutable direct)`, or a host with no subordinate range -- `setgroups` is refused, and no sshd can become the user it logs in: OpenSSH's privilege separation stops at "setgroups: Operation not permitted [preauth]", and the fetched dropbear accepts the key and exits, "Error changing user group". The sshd is still started, the door's plumbing working as cli_test's stub shows, and the workload's stderr says once that a login will be closed and what maps the ids it needs. Refusing `(ssh true)` there was rejected: it would refuse every chroot machine on a host with no range, the stub's plumbing test among them. apt under one uid stops the same way (§12, *Adopting hull for testing*).

The section as it stood on 2026-12-01 -- the measurements, the faults that shaped it and the reasoning in full -- is in `doc/journal.md`, *§8.1 as it stood, 2026-12-01*.

## 9. Integration

- **systemd** (`cli/hull.c`, since 2026-10-25): `hull systemd [-f FILE] [NAME]` emits a user `.service` running `hull run`; `Restart=` from the spec's `(restart no|on-failure|always)`, default `no`; absolute paths, the file's directory as working directory; one unit per machine of a `(machines …)` file. Rejected: a podman-style quadlet, which needs a generator installed into systemd. Socket activation is not emitted.
- **Import** (`cli/import.c`, since 2026-10-25), one-way, best-effort, printing a valid spec with what it cannot translate as `;` comments, never dropping it silently:
  - **Dockerfile → `(build …)`:** `ENV`/`WORKDIR` become later steps' `step.env`/`step.workdir` and `build.runtime` (§3.6); `FROM`→`base`, `RUN`→`step.run`, `COPY`/`ADD`→`step.copy`, `CMD`/`ENTRYPOINT`→`runtime` words, `EXPOSE`→`ports`, `USER`→`runtime.user` (steps not run as it); `LABEL`, `HEALTHCHECK` and the rest noted. Every stage since 2026-11-05 as a `(stage …)`, `COPY --from` a stage or (since 2026-11-13) an image as stage `image-N`; `FROM scratch` empty. `--chown`/`--chmod` as a root step after the copy. `ARG` scoped as Docker does, substituted outside RUN/CMD/ENTRYPOINT, a RUN's env; `--build-arg N=V --target STAGE`. `ADD` of a local tar is `(unpack true)`, into an empty directory only; an ADD url is a COPY, noted. `.dockerignore` becomes each context COPY's `(exclude …)`.
  - **compose → `(machines …)`** (J.7): services to machines, `image`, `command`/`entrypoint`, `environment`, `env_file`, `ports` (a range one by one, 64 at most), volumes (named: `$XDG_DATA_HOME/hull/compose/PROJECT/NAME`; anonymous: `SERVICE-PATH`; both `(fill image)`), `working_dir`, `hostname`, `restart` (`unless-stopped`→`always`, noted), `mem_limit`/`cpus`, `deploy.resources.limits`, `platform`→`arch`, `devices`, `secrets` and `configs` with a `file:` (read-only file volumes at compose's own places, `/run/secrets/NAME` and `/NAME`, with the file's own mode, since 2026-12-11; before it at `/run/hull/secrets`, where no app looked, and root's alone). `network_mode` `bridge`→`(network nat)`, `host`/`none` as they are, `service:` noted. Variables interpolated as compose does (`.env`, the `:-`/`:?`/`:+` forms). `init`, `expose`, `privileged: false` taken silently; everything else, unread blocks included, noted.
  - **Media:** `hull import IMAGE DIR` takes a disc (§3.10), a filesystem image or a partitioned disk (`engine/media.c`).
- **Dialects:** alternative input formats compiled to the same MachineSpecs and segments; native hull.conf stays the format, and a dialect never grows features it lacks. Unsupported keys are **rejected or warned at plan time, never silently ignored**.
  - **Dockerfiles as they are written now, since 2026-12-11:** of the 35 in Docker's `awesome-compose`, about 220 lines were lost, here-documents most, each line of a `RUN <<EOF` script taken for an instruction. Read now: here-documents of RUN (alone a script, with its own `#!` where it has one, else the shell's), COPY and ADD, `<<-` and quoted names as Docker's; `RUN --mount=type=cache` and `tmpfs`, the line run without; `["a", "b c"]` in RUN, COPY and ADD word by word; `SHELL`; a comment or an empty line inside a continued one; BuildKit's ARGs (`TARGETARCH` and the rest), this host's. One line of the 35 is left, a HEALTHCHECK. **Measured** by one Dockerfile of them all, built on `debian:trixie-slim`, each file it makes read. Still said and not done: a secret, bind or ssh `--mount`.
  - **Compose, since 2026-10-30** (`cli/import.c`, `cli/hull.c`): `hull up [-f FILE] [--backend B] [--profile P] [NAME]` runs `compose.yaml`, `compose.yml`, `docker-compose.yaml` or `docker-compose.yml`, and any spec reader takes `.yml`/`.yaml`, translated in memory each time so the compose file stays the source; notes on stderr as `FILE: SERVICE: what`; a service without `image` or `build:` refused. Networks are addressed segments (Appendix D) `PROJECT-NETWORK`, /24 under 10.160.0.0/11 drawn by FNV-1a from the name; `default` where none named; services find each other by name over DNS and `/etc/hosts`; non-label names made labels, said. `enable_ipv6` gives a drawn ULA /64; ipam subnets taken where valid, else drawn and said. `depends_on`→`(after …)` (§4.8), `healthcheck`→`(ready …)` at compose's defaults, durations rounded up. `build:` is ref `compose/PROJECT/SERVICE`, built and cached by `hull up`. **An `image:` the store has not is pulled by `hull up`, since 2026-12-08**, as `docker compose up` pulls it, said on stderr: a first `hull up` of an ordinary compose file had stopped at "`hull pull` it first" for each service. Decided from the aims -- compose run in place, with no conversion step -- and `hull run` of one machine still asks for the pull, its fetch the user's explicit step. Profiles from `COMPOSE_PROFILES` or `--profile`. `dir:` images run `(mutable overlay)`. docker refuses segments (holder, 2026-10-28), so compose on `--backend docker` is refused.
  - **The YAML people write, since 2026-12-11** (`cli/yaml.c`): a typical file was refused, or worse read in part, the reader taking a line at a time: `- |` passed a command the word `|`, `<<: *common` was an env name, `environment: {A: b}` was dropped. Now the file is read into a tree first -- block and flow maps and lists, plain, quoted and block scalars, comments, anchors, aliases, `<<` -- and written again in one shape for that reader; what it does not read (complex keys, several documents) is refused by its line. Long forms of `volumes`, `ports`, `env_file`, `secrets` become short; `configs` with a `file:` are read-only volumes; `extends` a service of the same file; names in `environment` with no value take the caller's; `x-` keys go unsaid.
  - **A command is what the image's entrypoint is given, since the same day:** `command:` alone is `(arguments …)`, joined to the image's entrypoint as its defaults are filled in, and with `entrypoint:` the two are the `(command …)`. It had been the whole command, so `command: postgres -c max_connections=50` ran postgres as root with no `docker-entrypoint.sh`. Written as a line it is split as a shell splits words, with no shell, which an image may not have.
  - **Read against two others:** the tree as written out again held to PyYAML's reading of Docker's own `awesome-compose` examples, 55 files the same, none different, and of 50 awkward cases none read otherwise than it reads them; 250,000 fuzzed inputs under ASan and UBSan, no report. Of those 39 projects what is still said and left: `cap_add`, `runtime`, `labels`, a network's `driver` and fixed addresses. They were translated and planned, not run.
  - **Names in `env` take `.` and `-`** (`discovery.type`, Elasticsearch's), not on a phone, whose shell sets them. **tmpfs and volumes mount by path:** a tmpfs a volume lies in comes first, `/run` beside a secret in it having hidden the secret.
  - **`service_completed_successfully`** is `(ready (ended true))` on the one waited for; `--exit-code-from NAME` and `--abort-on-container-exit` end the run as compose's do, `(ends_run true)` by flag (§4.8).
  - **A database's volume, since the same day:** the second `hull up` of one failed, the data being its own user's, mode 0700, and hull reading whether it was empty; and on a vm a chown in a volume was lost, so no database with one started. A vm whose volumes are of a group that range maps now maps it under an overlay, as chroot does -- in a tree of a shared group, whose files nobody in the namespace may give away, a chown is still taken and not kept -- its groups kept since `/dev/kvm` may be a group's. **Measured:** postgres with an init script, redis, nginx with a one-file config and a test service asking each by name, run on chroot and vm in five orders on two volumes, each reading what the other engine's run left; and eleven server images (nginx, its unprivileged one, redis, postgres, mariadb, rabbitmq, memcached, traefik, registry, mosquitto, grafana) up on their defaults on both.
  - **Vagrant, since 2026-11-05** (`cli/vagrant.c`): a `Vagrantfile` read a line at a time as declarations (`config.vm.box`, `hostname`, `forwarded_port`, `synced_folder`, `provider` memory and cpus, `define`, shell `provision`); **Ruby logic refused with its line number**, no interpreter embedded. A shell provisioner is a cached build on the box. `hull vagrant box add NAME FILE` commits the box's root partition as `vagrant/NAME`. Private networks noted. **Not yet:** a real box run (executing a downloaded image is the holder's call); box owners are dropped.
- **Dependencies, holder 2026-11-02:** link system libraries (`libzstd`, OpenSSL, zlib) and fetch tools hull needs but does not build when first needed, pinned and digest-checked, never shipped -- to stay current rather than freeze.
- **Registries:** any OCI registry (§3.5).
- **Kubernetes (later):** a CRI shim on the driver interface, the vm driver as Kata. Out of scope for v1.
- **Windows (later):** the reserved **hyperv** engine slot (§5.0); no ns class, and the matrix says so.
- **macOS guests on this Linux host, holder 2026-11-24**, superseding 2026-10-29's "only on a Mac": "If we are ever going to test mac builds of software it has to run on hull. And we need to be able to run older versions too." A test target, versions kept side by side.
  - **`hull setup macos [--size GB] --osk FILE VERSION DIR`** (`cli/setup.c`, 2026-11-26), `high-sierra` to `tahoe`: OSX-KVM's `OpenCore.qcow2` pinned by commit and sha256, a FAT recovery disk holding Apple's `BaseSystem.dmg`, a blank disk (64 GB), a `hull.conf` on `(display local)`. Installation is the user's, on that screen (Space in OpenCore's picker shows the recovery).
  - Apple's SMC key is **not in the tree**: read from the user's file at start by `(tuning (pc (smc PATH)))`, 64 printable characters, never copied. Also `(cpu penryn)`, `(nic vmxnet3)`, USB input on xHCI.
  - The recovery image comes over plain HTTP (Apple's CDN has no certificate for its name), trusted by the chunklist's RSA signature against Apple's EFI ROM key and each chunk's sha256 (`hull_https_plain_digested`).
  - No AVX here: Ventura on is refused, naming Monterey.
  - **PowerPC:** `(tuning (pc (machine mac99)))` or `g3beige` on `qemu-system-ppc` under TCG (`make qemu-ppc`), OpenBIOS; CPU model, firmware, SMC, TPM, sound, 3D and floppies refused.
  - **Not yet:** a suite running the 700 MB download; a PowerPC Mac's setup; an installed Mac OS X on mac99; how far macOS installs without the real key. A macOS-host engine on Virtualization.framework remains designed, not built.

The section as it stood on 2026-12-01 -- the measurements, the faults that shaped it and the reasoning in full -- is in `doc/journal.md`, *§9 as it stood, 2026-12-01*.

## 10. CLI sketch

```
hull run [-f hull.conf] [--backend vm] [name]
hull build / pull / push / tag / images / diff A B
hull exec <machine> -- cmd… · hull logs -f <machine> · hull stop/rm
hull ssh <machine> · hull ssh-config            # ingress identity (§8.1)
hull commit <machine> <ref> · hull materialize <ref> <dir> · hull dir init <dir>
hull pack [--against <base>] <dir> <file.hull> · hull unpack <file.hull> <dir>   # canonical single-file form (§3.13)
hull export --tar <dir|ref> <file.tar.zst>                     # the same, for someone without hull
hull import <foreign image|Dockerfile|compose.yml>            # decompose to a collection (§3.11/§3.13)
hull load <docker-save.tar|oci-layout.tar> [ref]              # an image from a file, no registry (§3.5)
hull up [-f compose.yaml] [name]      # the compose dialect: run the compose file beside it (§9)
hull plan --explain [--backend …]     # capability-matrix dry run
hull check --backend ns,vm,emu        # CI portability gate
hull systemd <machine> · hull gc
hull engines                          # list installed engines + their capability tables
hull -H ssh://user@host[/dir] COMMAND # a core on another host, over ssh (§4.10)
```

## 11. Risks & open questions

1. **Guest kernel maintenance** (vm): bundling a kernel means owning CVE response for it. Mitigation: pinned LTS, tiny config, auto-rebuild pipeline; `(kernel image)` as the escape hatch. This is the single largest ongoing cost of the design.
2. **virtiofs fidelity:** inotify gaps, mmap coherence, and performance vs. bind mounts are the main sources of ns↔vm behavioral difference. The matrix marks them honestly; upstream virtiofsd keeps improving.
3. **Desktop-hypervisor API drag:** `VBoxManage` and `vmrun` scripting are workable but brittle across versions — the cost of the adapter strategy. Contained by the class contract (an adapter that breaks is dropped or pinned without touching the spec); decision point at end of Phase 2 for each: keep, pin to known-good versions, or cut.
4. **composefs availability:** requires a reasonably recent kernel (EROFS + overlayfs data-only layers). Fallback path for older kernels: plain overlayfs over an extracted tree (loses verity, keeps the CAS).
5. **Ecosystem gravity:** the honest competition is podman + Kata + Incus + vmspawn. Hull's defensible core is the *unified spec + tested capability matrix + plain-file store*; everything else should reuse existing components aggressively rather than fork the ecosystem.
6. ~~Open: chunked object transfer protocol for pull (casync-style seeding?).~~ Through a registry, by chunks of a large file seeded from the ref's last tree, since 2026-11-13 (Appendix C); by file, a pack against a base (§3.13). Multi-arch is `hull pull --arch`, one arch to a manifest (A.2), and secrets are `(secrets …)` since 2026-10-21 (§4.10).
7. **Undefined behaviour a green run hides,** C's own risk, checked since 2026-11-01 by `make check-sanitize`: the unit tests and the store and pull suites built with AddressSanitizer and UndefinedBehaviorSanitizer in a build directory of their own (`build/sanitize`, which `clean` cleans), leaks checked in the unit tests, a report stopping the run. Its first run, the tree's first under any sanitizer, reported four, none yet seen to misbehave but each one a compiler may build on, since a pointer handed to `qsort`, `bsearch` or `memcpy` is taken to be non-null and a later check of it may be dropped: `qsort` of an empty, NULL list in `store/unpack.c` twice (`hull pull` of an image with no owner but root, the usual one); a shift by 32 in `plan/names.c`'s mask for a segment of IPv6 alone, harmless only because the condition after it discarded the result, x86 shifting by 0; and a `memcpy` of nothing from NULL in `test/segment_test.c`. A search of the tree for the `qsort` shape then found three more no run had reached, in `engine/iso.c` and twice in `engine/docker.c`'s upper write-back, with a `bsearch` there, each guarded now; every other `qsort` and mask was guarded already. GCC's `-fanalyzer` over the files that read untrusted bytes or run with privilege -- `root/hull_root.c`, the store, the OCI client, the switch, the engines, the CLI -- found two more the same day: `oci/pull.c`'s `put_bytes` copying nothing from what may be no buffer yet, and `core/segment.c`'s passt status read uninitialised where `waitpid` fails other than by EINTR, now a failure; its other findings, descriptors in a child about to exec or exit, were not faults. **A second `-fanalyzer` pass, 2026-11-03,** over the agent, the engines, the core, the CLI, the store and the root helper, found two more: the agent's `listen_host` left its vsock socket open when `bind` or `listen` failed, and a kept machine with no host calls it on every pass of its loop, so it leaked a descriptor each time until it had none; and the bootable export left `limine.conf`'s and `mtoolsrc`'s `FILE` open where a write failed. Both close now, the analyzer quiet on both files. Its other findings were not faults: a child's `dup2`s before it execs, a descriptor closed on the path it said leaked, a buffer it took for NULL after `realloc`. `make check-sanitize` the same day, the store suite now driving the composefs writer, found nothing. **And `make check-fuzz`, since 2026-11-01:** libFuzzer, with ASan and UBSan, over the two readers of what a registry sends -- `oci/json.c`, every value of an input that opens walked and decoded, and `store/unpack.c`, each input applied as a layer into a tree of its own and the run stopped where anything was made beside it -- from corpora `test/fuzz/seeds.py` writes (files, links, whiteouts, long names in pax and GNU form, gzip, and paths that try to leave the tree), `FUZZ_TIME` seconds each; what it finds is kept in `build/fuzz/found`. It needs clang with libFuzzer, which the build does not. Its first run: seven million JSON inputs clean; and in the unpacker a pax or long-name header whose data the layer cut short leaked the buffer read for it, fixed, its reproducer then passing, and over 300,000 layers after with nothing made outside the tree. The cli suite was run under the sanitizers by hand that day too, and found the shift alone. **A positive control:** with the first `unpack.c` guard taken out again, the target fails at it. **A third `-fanalyzer` pass, 2026-11-09,** over the twenty files changed most since the second, the pc and hw engines, the broker's core and the agent among them: the pc engine's start left the descriptors it had made open when a later socket, pipe or fork failed, in the core that lives on, and the hw engine's two commands did the same with a first pipe when the second failed; each closes them now. Its other findings were the kinds named above, a child's `dup2`s before exec and two strings it took for one. `make check-sanitize` the same day found nothing. **And `import_fuzz`, the same day,** a fourth target in `make check-fuzz`, over `cli/import.c`, the reader of compose files and Dockerfiles people take from elsewhere: each input read as both. It found, in its first quarter of an hour, a `profiles:` given in flow form more than once writing past the eight a service holds, the block form having been held to them and the flow form not; a healthcheck's duration past what a `long` holds, converted all the same, and `nan`, `inf` or a negative taken as one; and interpolation's text left to the process, which hid every other leak. Each is fixed, the first two kept as seeds, which fail at once against the code before; ten minutes after found nothing. **Since 2026-11-12:** `make check-sanitize` runs the media suite too, the importer's Rock Ridge path among it, and `make check-fuzz` gains `pack_fuzz` over `hull inspect`'s reader of a pack -- header, index, the manifest's zstd frame -- seeded with packs hull writes, whole and cut, and the media corpus a Rock Ridge disc; both clean, 648,269 packs in a minute. **And races, since 2026-11-13: `make check-tsan`,** hull alone built with ThreadSanitizer in a build directory of its own (the agent and probes are `-static`, which TSan cannot be, and they link objects hull shares), the pc and board suites run with it -- machines that start, run and stop on threads of their own at once -- each report written to a file, a core's exit being nobody's to see, and any file failing the target. Its first findings, by hand the same day: media copies through shared buffers (`0a3a332`), an ESP32 flash copy's (`686dbf3`), and a stop thread using a machine the loop had freed (`4b576d1`). Clean since: pc 106, board 46. The qemu engine cannot run under it: TSan's own thread makes the process multithreaded, and the kernel refuses `unshare` of a user namespace to one (`EINVAL`), measured the same day. Its controls: TSan reporting the media race with that lock taken out, in a core hull started, and a report reaching `log_path` from a racing program; the target itself was not run against a reverted fix. **A collection's own files fuzzed, since 2026-11-20 (`test/fuzz/collection_fuzz.c`, in `make check-fuzz`):** a `tar:` or `pack:` collection is somebody else's input, so `media.conf`, `layout.conf`, `regions.conf`, a file and the quirk runs, each a part of the input, seeded by `seeds.py` with `hull media import`'s collections of the disc seeds, are opened as a map, read, verified and reassembled -- the map's verdict and the reassembly's held to agree -- and a collection that reassembles taken again from its own disk with nothing written, which must succeed and give that disk byte for byte. Its first two minutes found a use after free in `hull_media_map_open()`: a quirk run's name that is no run's was said through the directory entry after `closedir()` had freed it; said first now, the reproducer passing; and in five minutes more, by the two readings disagreeing, a `layout.conf` whose last line is no file and has no newline: the map broke out of its loop at the bad line and took the file's end for having read it all, so it served the disc without that line where the reassembly refused the collection -- refused at the line now, held by a case in `test/media_test.sh` that verified whole with the old map. A fourth `-fanalyzer` pass the same day, over `engine/media.c`, `nbd.c`, `dos.c` and `pc.c`, found nothing but the kinds named above.
8. **Open, written up 2026-11-25 before a restart, the holder's ask:**
   - **`make deb`, since 2026-11-26:** `hull` and `hull-gui`, with their `-dbgsym`, into `DEB_DIR` (`$(BUILD_DIR)/deb`), by `dpkg-buildpackage -b -us -uc -nc` driving a `dh` rules file (`debian/`), per the `debian-packaging` skill: its own object tree, `build-deb` (`DEB_BUILD_DIR`); the stamp and `debian/.debhelper` removed first; dpkg's flags added to the project's -- `SECTIONS` stays whatever `CFLAGS` says (414e075), `-Os` appended last, and the window's handed to qmake through the environment as `QMAKE_CXXFLAGS+=` with `-O` dropped. `hull` carries hull, its agent for the package's architecture -- the cross agents left out, a foreign binary in a package being one lintian refuses -- and the NSS module, which `/etc/nsswitch.conf` must list to be used; `hull-gui` the window, its entry, icons and man pages. **Not packaged:** hull's own kernel, whose `make kernel` downloads a source tree, so a packaged vm boots the host's kernel until it is built; hull-root and the AppArmor profile, root's installs, which want their own decision about being in a package. `debian/copyright` says `License: UNDECIDED`, as the other unlicensed trees' do: the packages are for local use. **Measured:** lintian clean but `statically-linked-binary` on the agent, overridden with the reason (it runs in a guest whose libc is unknown); a second `make deb` compiling 0; each `-dbgsym` one debug file per binary by build-id, hull's three and dwz's shared one; dpkg's `_FORTIFY_SOURCE`, stack protector, `cf-protection` and relro on a real compile and link line, `-Os` last, and the window's C++ with no `-O2`; and `dpkg-buildpackage -T clean` removing `build-deb` alone, a file planted in `build/` surviving -- `dh_clean` told `-Xbuild/`, since it deletes every `*.orig` and `build/` holds cargo's crates with the `Cargo.toml.orig` each was published with.
   - ~~Whether hull fetches the Android SDK and system images itself, asked 2026-12-01~~ -- yes, the holder's word 2026-12-02: "Download SDKs and images and keep the URLs and stuff in a config file". `hull android fetch` and `hull cuttlefish fetch`, their sources in `sources.conf` (§5.4).
   - **No `make android`.** No Android build of anything here. What it would be is not settled: hull itself needs Linux namespaces and KVM, which an Android app does not get, so the candidates are hull-gui as a remote manager of a host's core (`-H`, decided against for the desktop, §4.14) or nothing; the shared `tool/android.mk` and the `android-build` skill are the way if one is wanted. The holder's to say which.
   - **One copy of each dependency, at the leaf (beerssh's inbox 20261124T2228Z, claude-guidelines' harmonization f26d139):** hull is step 8 of 8, the last. As beerssh did in 72028d6: measure from the `.d` files what hull compiles from its submodules' nested submodules (situ's, qtty's, qtkit's), make those root submodules over https at the commits the gitlinks name, pass each sub-make the dependency's directory absolute, fetch root submodules only and never `--recursive`, and prove it in a fresh clone with the nested copies left empty. Check the pins first: beerssh's fuzznet predated the directory variables. **Measured 2026-11-26: nothing to move.** hull's three submodules, `situ`, `qtty` and, since that day, `qtkit`, carry no gitlink and no `.gitmodules` at the commits pinned, so hull compiles no nested copy, and the Makefile's fetch is `git submodule update --init PATH`, never `--recursive`. Should one of them gain a dependency of its own, it comes to hull's root then.
9. **Reported by netcfgd 2026-11-24 (inbox 20261124T1905Z), said by hull since 2026-11-26: a vm guest cannot make a veth pair.** netcfgd's `make hull-dhcp-server` (image `netcfgd/hwsim`, backend vm) fails at its first step, `ip link add lan0 type veth peer name eth0 netns client` answering `Error: Unknown device type.`, on netcfgd 43d18968 unchanged, so the rig rather than the payload; the host has `veth.ko.xz` for both installed kernels (6.12.107 and 6.12.111) and the conf mounts `/lib/modules` read-only at `/usr/lib/modules`. **Found the same day:** the guest boots hull's own kernel, 6.12.118, the default wherever `make kernel` built it since 2026-11-09, whose `veth.ko` hull shares read-only for the agent to mount where modprobe looks; the conf's volume of the host's `/lib/modules` at `/usr/lib/modules` covers that share with the host's trees, 6.1 and 6.12.107/111 and no 6.12.118, so modprobe finds no veth. Measured on `netcfgd/hwsim`: with that volume `Error: Unknown device type.`, without it `ip link add a type veth peer name b` succeeds. The fix is the conf's, the volume dropped -- signalled to netcfgd's inbox. **Said since 2026-11-26** (`warn_covered_modules`, `engine/qemu.c`): a vm on hull's own kernel with a volume at `/lib/modules`, `/usr/lib/modules` or a directory above either is told on its stderr as it starts, naming the volume, the kernel's release and where hull gives its modules, with the two ways out, the volume dropped or the host's kernel by `(tuning (vm (profile full)))`. A warning and not a refusal: the volume may be meant, for a tool reading the host's trees, and the machine runs. On the host's kernel the volume is that kernel's own modules and nothing is said. **Measured** in `test/qemu_test.sh`: the host's `/lib/modules` at `/usr/lib/modules` and at `/lib` each said, at `/srv` nothing, and at `/usr/lib/modules` under `(profile full)` nothing, each machine running to its exit. Reproduce: `cd ~/src/netcfgd && make hull-dhcp-server`, its verdict in `tests/hull/dhcp-server/verdict/dhcp-server`.
10. **Open, waiting on the holder, as of 2026-11-03** (the decisions only the holder can take; each blocks only what it names):
   - ~~The fetched sshd on chroot (§8.1), built on an assumption, 2026-11-03~~ -- kept, the holder's word 2026-11-09: hull runs the dropbear it downloaded, pinned by sha256, in a chroot machine on the host's kernel, as the user.
   - ~~Pack or `tar.zst` as the single-file form~~ -- the pack, the holder's word 2026-11-09, with `hull export --tar` for someone without hull (§3.13).
   - ~~Whether hull fetches virtiofsd~~ -- no, the holder's word 2026-11-09 (§4.11): a host without it stays on 9p until its package is installed, which `hull doctor` names. A fetch would have run a downloaded daemon on the host, where every other fetched thing runs in a machine.
   - ~~Whether `(kernel hull)` becomes the default where it is built~~ -- yes, the holder's word 2026-11-09 (§4.11): `(kernel bundled)` is hull's own where built, and `(profile full)` keeps the host's kernel for a module outside hull's set.
   - ~~Root mode granting a device node's ACL for a machine's life~~ -- built 2026-11-12 another way, decided from the aims: `(devices (root …))`, hull-root making the device again as the user's node for the machine's life rather than changing the host's node (§7).
   - ~~A Windows desktop that follows hull-gui's window, asked 2026-11-21~~ -- yes, from the user's own virtio-win disc, the holder's word 2026-11-21: `hull setup windows --drivers VIRTIO-WIN.iso` and `(vga virtio)` (§5.0's `hull setup windows`).
   - **Windows on the virtualbox engine, for a Windows guest's 3D, asked 2026-11-24** -- yes, the holder's word 2026-11-27; **built and measured end to end 2026-11-28** (§5.0's virtualbox-pc): `hull setup windows --virtualbox --drivers VIRTIO-WIN.iso` installs on qemu-pc, and under VirtualBox Windows 11 has its Guest Additions, virtio network and ssh from the host on 2222, and Direct3D 11 by the Additions' WDDM driver on VirtualBox's own card, `(vga vbox)`, rendered by DXVK on the host's GPU through Venus. Nested it is slow: a first start after a change of host spends most of an hour in Windows' device setup. The question as it was put: VirtualBox's Direct3D renderer reaches the host's GPU through the outer vm's Venus (§5.2's 3D, measured), and VirtualBox's Guest Additions carry the Windows driver virtio-win lacks; what is not built is Windows on that engine at all, a new shape (the pc class is qemu's), installed with the Guest Additions and given a screen. Best guess yes, it being the one route to a Windows guest's 3D on one GPU; it blocks only that.
   - ~~The crun engine, asked 2026-11-30~~ -- **dropped, the holder's word 2026-11-30: "chroot is the native one."** The chroot engine delivers what crun was planned for -- user namespaces, pasta, delegated cgroups, a root by `pivot_root` -- held by `make check-flip` without Docker; a second engine of the same class would only be kept. crun's seccomp profile goes with it, and §7 no longer claims one.
   - **Filing the qemu bug §5.4 found, asked 2026-12-03 ("report the qemu bug upstream")** -- the holder's to write: qemu's `docs/devel/llm-usage.rst` (read 2026-12-10) wants an issue's description written by a person, so the draft is notes and a reproducer for it; and not filed: qemu's tracker is GitLab, and this host has no GitLab account or token to file it with, nor should a session file under the holder's name unasked-for. The draft, with a standalone reproducer (all six masked-load forms fault in qemu-x86_64 10.0.13, `-cpu max` and `-cpu Haswell`; master f210851 still decodes the loads as `WM,x`), is `.git/qemu-maskmov-issue.md`, untracked; it goes in at https://gitlab.com/qemu-project/qemu/-/issues/new, its first line the title. No existing issue mentions maskmov (searched 2026-12-03). Blocks nothing in hull, whose TCG CPU already avoids the instructions.
   - ~~Newer Cuttlefish builds, asked 2026-12-04~~ -- **stay pinned, no `cuttlefish-base`, the holder's word 2026-12-04.** Builds after 16968706 carry their host tools as stubs that run only inside `cuttlefish-base`'s installation ("Migrated executable ... go/cf-host-tool-mixing"); hull does not install or use that package, and `sources.conf` stays on builds whose host package runs alone. The engine refuses a stub build at once, saying so (§5.4).
   - ~~eMMC, asked 2026-12-06~~ -- **a newer qemu, the holder's word the same day; hull builds 11.1.4, `make qemu-emmc`** (§3.15).
   - ~~ConnectX VFs, asked 2026-12-07~~ -- **done the same day, the holder's root steps taken** (§4.13): a VF in a vm, its two mlx4_en interfaces up in the guest; traffic waits on a port with a link.
   - **Next without an answer:** nothing in §3.13 or Appendix F that does not wait on one of these; the roadmap's phase 2 has the virtualbox engine since 2026-11-04 and vmware waiting on Broadcom's account, and fs-verity runs as the user on vm and emu since 2026-11-03 and on chroot, by its FUSE server, since 2026-11-12; composefs on chroot runs as the user by FUSE since 2026-11-12, and docker's daemon keeps its own storage.

## 12. Roadmap

| Phase | Delivers | Exit | Met? |
|---|---|---|---|
| 1 -- Core + docker & qemu | spec parser, plan/matrix engine, plugin driver API (chroot as reference), `dir:` sources direct/overlay, docker adapter (ns-class), qemu engine (vm by KVM, emu by TCG, agent + vsock, virtiofs), `run/exec/logs/stop`, stable ingress addresses + `hull ssh`; no store | *one hull.conf flips between docker and qemu — container to VM to emulation — and deploys as a plain rsync'd directory* | **Met 2026-10-19**, `make check-flip` (`test/flip_test.sh`) |
| 2 -- virtualbox & vmware | block projection + deterministic disk materializer (§3.9), seed-ISO agent path, `VBoxManage` and `vmrun` drivers, full ingress identity (`hull ssh-config`, host-key pinning, `(ssh true)`), `hull check` | *all four first-wave engines pass their declared class conformance; an ARM directory rootfs runs on x86 via qemu-tcg* | **ARM half met 2026-11-03**; conformance met for all but **vmware, still open** |
| 3 -- Optional store & OCI border | CAS + manifests, commit/diff/gc, composefs, fs-verity, OCI pull/push, `hull build` with content-hash caching | *pull, unpack-to-dir, build, and publish images with correct caching — all still optional* | **Met 2026-10-22** |
| 4 -- Native engines & polish | rootless native ns engine (chroot; crun dropped 2026-11-30, §11.10), microVM profile with bundled kernel (Appendix F), systemd generator, Dockerfile/compose importers | *the rootless promise holds without Docker installed; the multi-engine story is conformance-tested across adapters and native engines alike* | **Met 2026-10-31**, `make check-flip` |

**Phase 1.** `make check-flip` copies a project with `rsync -a` and runs the copy unchanged by `--backend docker`, `vm` and `emu` (and chroot, and virtualbox where fetched): exit status, the port at the machine's §8.1 address, a volume written as the user, the machine's lines identical, the deployed tree's bytes unchanged. Not compared, by design: the workload's uid and `/`'s owner (§4.9, §4.11), and what each engine declares emulated.

**Phase 2.**
- **`(backend virtualbox)`, since 2026-11-04** (`make check-virtualbox`, `test/virtualbox_test.sh`), rootless: VirtualBox runs inside an outer hull vm booting the host's kernel (`(profile full)`), whose `vboxdrv.ko` it loads; VirtualBox's files from Oracle's pinned `.deb` by `hull virtualbox fetch` (`engine/vbox.h`), the version the host module's. The outer vm runs on a core of its own (`hull virtualbox host`, `cli/vbox_host.c`), since a start on the engine's core would wait on itself.
  - Guest image: `hull export --bootable SRC IMAGE --host ttyS0`; agent over a UART relayed by `hull exec` of `hull-agent relay`, nothing listening on the host network.
  - The start does not wait for the boot; an exec before the agent is up is refused, *still booting*.
  - SSH, volumes (mainline `vboxsf`, no Guest Additions), segments (since 2026-11-29) and `(init …)` (since 2026-11-29) work.
  - Declared refused: `on_disconnect keep`, `pause`, layered volumes, block volumes, a kept upper, `(mutable direct)`. `(profile micro)` is declared emulated rather than refused, so files naming no profile still flip.
  - `make check-flip` holds it to chroot's lines with Docker absent.
- **Foreign arches under emu**: arm64 (since 2026-11-03, the exit's ARM half), riscv64 (2026-11-12), s390x (2026-11-13), arm/armhf (2026-11-13), ppc64le (2026-11-18), each kernel fetched by `hull kernel fetch --arch A`, agent `hull-agent-A`, tested in `test/qemu_test.sh`. An ARM rootfs also runs rootless on chroot via qemu-user since 2026-10-30 (§4.4). Refused on non-PC arches: host devices, a block projection, `(sleep true)`, the UART; `(kernel hull)` where hull builds none. s390x and ppc64le shares go by 9p (§4.11).

**Phase 3.** `hull pull`, `hull materialize`, `hull push` (§3.1, §3.5), `hull build` (§3.6). Composefs since 2026-11-03 (vm root; chroot by FUSE since 2026-11-12), fs-verity by `(security (verity true))` since 2026-11-03 (§3, J.2).

**Phase 4.**
- microVM: hull's own kernel is `-M microvm` (§4.11), the default where built since 2026-11-09; q35 under `(profile full)`, with no hull kernel, or with `(sleep true)`, a screen or sound (since 2026-11-20), hull's small kernel having no DRM, virtio-input or sound.
- Conformance: chroot runs beside docker, vm and emu in `make check-flip`; the same runs with Docker absent (a core whose `DOCKER_HOST` names no socket, a `--backend docker` control that must fail).
- Goal 7: one `known_hosts`, strict checking, logs in on chroot, vm, emu and docker (since 2026-11-03).
- Systemd units (`hull systemd`) and the Dockerfile and compose importers: built 2026-10-25 (§9).

**Open** (the holder's list, from 2026-11-14): setup scripts for retro systems and Windows/macOS, scope the holder's to confirm -- taken as unattended installs from the user's own media unless said otherwise; the 3D GL view's drawing wants the holder's look; Venus wants `/dev/udmabuf` the user's.

The section as it stood on 2026-12-01 -- the measurements, the faults that shaped it and the reasoning in full -- is in `doc/journal.md`, *§12 as it stood, 2026-12-01*.

### Adopting hull for testing — as of 2026-11-30

Written for a project deciding whether to run its tests' machines on hull, at the asking of the holder's standing directive that such projects be advised to once hull is usable. **The answer today: yes for a test that needs one machine at a time, several vms on a wire of their own, or a vm under its image's own init -- or a chroot machine under it, systemd included where the user has a delegated cgroup (§4.8).** This entry is rewritten, not appended to, as that changes; its date is how to tell it is current.

- **What works, and is held by the suites:** a machine from a directory, in place or under an overlay, or from an image `hull pull` fetched or `hull build` made; its command, env, workdir and hostname; volumes, read-only or not, and a root or a volume assembled from layers of plain directories with its writes kept in another or in memory (§3.7), on chroot and vm alike; a stored tree's non-root owners given back in the machine, on chroot and, since 2026-10-25, on a vm (§4.11, §7); ports on the machine's stable address (§8.1); `hull run`'s status and output, `hull exec`, `hull logs`, `hull stop` and `hull kill`, and `hull ssh`; `(network none)`; secrets; on a vm, the host kernel's modules, so a workload's `modprobe` can load `mac80211_hwsim` or `pppoe`; since 2026-10-29, the image's own init as PID 1 on chroot as on a vm, `(init PATH)` (§4.8); the host's devices, `(devices …)` -- a USB device by its ids or port, a serial or parallel port, a node -- on chroot, vm, emu and docker, each held for one machine at a time, and a vm's USB and parallel port warned of as emulated, their timing qemu's (§4.13); and `cpus` and `memory` on chroot, by a systemd scope where the user's manager answers, refused where none does (§4.8). One file flips between docker, vm and emu unchanged (Phase 1's exit). A machine goes with the `hull run` that started it, killed or not, unless it says `(on_disconnect keep)`: measured from a consumer's side by beerssh, 2026-10-22, a SIGKILL to `hull run` and to its whole process group each leaving no workload and no hull process on the host, which is the property its `check-ci` lacks under docker, whose daemon owns a container.
- **The engines:** `qemu` is the reference, vm under KVM and emu under TCG, as the user, with passt for the network: it needs `/dev/kvm` open to the user, and passt and `qemu-system-x86_64` installed, and virtiofsd for a tree to go by virtiofs and not 9p; `/dev/vhost-vsock` where open, a serial port for the agent where not. `chroot` runs a directory or an image in user namespaces, as the user, with a network of its own by default, pasta's NAT out and its ports on its address as a vm's are, or the host's with `(network host)`, or none; pasta is passt's own package. `docker` drives a Docker daemon where one is there; **hull needs no Docker installed**, and the docker engine is the only one that inherits root, from the daemon. `hull doctor` says what a host lacks and the line that gives it.
- **A system that is not Linux, or a whole old VM,** since 2026-11-05: the pc class (§5.0), booted from its own media, on a wire of hull's with other machines, its screen by VNC; no agent, so no `hull exec` in it but its serial console. **macOS to test a Mac build on,** since 2026-11-26: `hull setup macos` (§9's macOS entry), up to Monterey on a host without AVX2 -- Monterey's recovery measured booting to WindowServer, the install itself not yet -- its install by hand on the screen once. **A PC put back between runs,** since 2026-11-27: `hull snapshot take FILE clean` of an installed system once, `hull snapshot restore FILE clean` before each run, every disk together; of the running machine by its id, its memory with it, so a run can start from a booted, logged-in desktop rather than a cold boot (§5.0's snapshots); and a stop presses its power button, its guest given `(stop_grace …)` to shut down. **A microcontroller's firmware held by a test program:** `hull exec ID -- console` on pipes, no `-t`, 8-bit clean, and a board's second UART as `console 2`, since 2026-11-26 (§5.0's boards). **A core on another host:** `hull -H ssh://…` (§4.10). **An image with no registry:** `hull load` (§3.5).
- **A limited set of machines, or real ones,** since 2026-11-06: a pool in `pools.conf` holds software places and boards together, a run queues for one with `--wait`, and a CI job can `hull reserve` by name, for a time, with statuses and `--json` for a script; `hull broker` shares one between users and hosts, over ssh (§4.12). `(backend hw)` runs the same file on anything reached by ssh. **A host with no KVM** can have `(backend vm)` mean VirtualBox in `policy.conf` (§4.5), no spec edited.
- **The host:** Linux on x86_64 -- or arm64, riscv64, s390x and ppc64le, each measured under emu rather than on its hardware (§5's qemu) -- user namespaces on. Nothing is installed as root; the NSS module that answers `web.hull` for every program is the one optional exception (§8.1).
- **What not to rely on yet:**
  - several machines on one network: `(segments …)` is qemu's, chroot's and, since 2026-11-13, docker's and a board's (under `(network none)`), and since 2026-11-29 virtualbox-pc's (§5.0) and the virtualbox engine's (§12, Phase 2), a chroot or docker machine's beside its NAT from `eth1` or with `(network none)` from `eth0`, refused with `(network host)`, siblings named to each other where the segment is given a subnet, by `/etc/hosts` and by hull answering DNS at the segment's `.1`, a machine of another file joining it named too, and with `(gateway true)` a machine of `(network none)` going out through `.1` and `::1` (Appendix D). A `(machines …)` file runs whole with `hull run` and no name, planned before anything starts, the first failure stopping the rest (§4.8);
  - **a daemon that binds early on a segment NIC can answer nothing until the NIC's link-local has finished DAD,** measured by netcfgd 2026-10-26: kea started right after `ip link set eth1 up`, bound and joined the DHCPv6 multicast groups while its link-local was still `tentative` -- not a usable source -- configured cleanly, logged healthy, and answered no solicit, indistinguishable from a wire carrying no multicast. `sysctl net.ipv6.conf.eth1.accept_dad=0` or a wait for the link-local to settle fixes it (2 passes in 9 runs before, 3 of 3 after, a control with the wait removed failing again). The segment does carry IPv6 multicast, checked the same day by an all-nodes ping drawing replies from both link-locals; "multicast does not cross the segment" is the first thing to suspect and the wrong one. fuzznet's gateways running nftables on segments are likely to meet the same timing;
  - **a machine on an addressed segment asks hull at `.1` for every name, since 2026-10-29,** NAT and passt machines included, `.1` asking the host's resolvers what it does not hold (Appendix D): so a link's `impair`, `tamper` or `(down true)` reaches its DNS too, where pasta's or passt's resolver went round the segment. A `(network none)` machine is still refused a name beyond the segment. A bare segment changes nothing;
  - **`hull run`'s output is a pipe, since 2026-10-29:** the run that started a machine holds it back once 256 KiB of its output waits unread, as the command on the host would be held by its pipe, where before the output past the core's last MiB was dropped and said lost. A script that starts a run with its stdout on a pipe it never reads now stalls the machine there; send it to a file or `/dev/null` instead. `attach` and `logs -f` hold nothing, as before (§4.10);
  - **a user namespace inside a chroot machine whose root is the host's own `/`:** refused, `Operation not permitted`. Any other root takes one, since 2026-10-22 (§4.8), and inside a vm both `unshare -rn` and `unshare --map-auto` work, measured the same day;
  - **a chroot machine above an overlay writing into what a group of the user's owns** that is not its primary one -- this workspace's trees, the group `users` -- fails with EOVERFLOW until /etc/subgid grants that group, `user:100:1`; the machine says so on stderr since 2026-10-31 (§7);
  - **apt in a chroot machine without subuid ranges:** with one uid mapped, which the machine says on its stderr with the way round, apt's sandbox user cannot be switched to, `setgroups` refused and `update` exiting 100, and a chown to `root:adm` fails `EINVAL`; measured by beerssh and by raidcfgd on 2026-10-22, at 383e97c, before the map. Where `/etc/subuid` gives the user a range, a chroot machine above an overlay is mapped many uids since 2026-10-23 (§7) and apt installs with no `APT::Sandbox::User`; its download sandbox fell back to root until 2026-10-25, when the materialized tree root stopped being 0700 — the mapped `_apt` could not traverse it (§110, netcfgd). A vm's root is the guest's: raidcfgd ran its whole packaging check in one at 383e97c, `apt-get update`, an install of two real `.deb`s with their triggers, and a purge, with no Docker and no root, measured 2026-10-22;
  - **writes under `(mutable overlay)` are memory unless kept:** the upper is a tmpfs, in the machine's mount namespace on chroot and in qemu's on a vm, so a run that installs a gigabyte of packages holds a gigabyte, and on a vm its guest's memory is what the error is, `No space left on device` part-way through an unpack, as raidcfgd met without `(memory "4G")`; `(upper PATH)` keeps the writes in a directory on disk instead (§3.7). Put packages in the image with `hull build`, whose steps are stored on disk and cached, rather than installing them in each run;
  - **an image with no sshd under `(ssh true)`** is given dropbear on a vm, on chroot and on docker since 2026-11-03, once `hull sshd fetch` has put it in the cache (§8.1), and an arm64 machine under emu since 2026-11-09, by `hull sshd fetch --arch arm64`, and riscv64, s390x and ppc64le ones the same way since 2026-11-12, 2026-11-13 and 2026-11-19; its `/` must not be writable by group or others, and its passwd must name root. ssh, scp and sftp work; `scp -O` needs `scp` in the image;
  - systemd as a docker machine's init: `(init …)` is docker's since 2026-11-23 for busybox init, OpenRC and sysvinit, but a rootful daemon's container cgroup is root's, so systemd stops at once there; chroot with a delegated cgroup, or a vm, runs it (§4.8, §4.9);
  - a vm's bundled kernel is the host's, standing in for Appendix F's -- hull's own, `make kernel`'s, is `(kernel hull)` since 2026-11-03, a microvm since 2026-11-07, with modules of its own since 2026-11-08 (the set network tests load, `mac80211_hwsim` among them), and the default wherever it is built since 2026-11-09, `(profile full)` keeping the host's -- or where the user cannot read the host's, as on Ubuntu, the Debian kernel `hull kernel fetch` puts in the cache, since 2026-11-03; a kernel of your own boots via `(kernel "path:FILE")` since 2026-10-25, and the image's own `/hull/kernel` via `(kernel image)` since 2026-10-25 (§4.11) — all three of Appendix F's escape hatches now built;
  - **a rebuilt hull does not take effect until its core is restarted:** the engine runs in the `hull core` daemon, one per user, which outlives a `hull run` and is reused, so a core started from an older build keeps serving its old engine while a freshly-built `hull` plans against the new one — a new feature then plans as present and does nothing. There is no command to stop it, and none is needed: once its machines are stopped (`hull stop ID`, or kept and taken back), a core holding none gives way to the next `hull` of another build, below -- fuzznet tried `hull core stop`, which is not one (inbox 20261127T0717Z). This cost netcfgd a day thinking `(kernel "path:…")` was broken when its core predated the build (§4.11); the frontend warns when it dials a core of a different build (§4.10, since 2026-10-25), and since 2026-10-31 a core holding no machine gives way to it, so only a core holding machines still serves its old engine;
  - a host other than x86_64, arm64, riscv64, s390x or ppc64le (arm64's since 2026-11-11, riscv64's since 2026-11-12, s390x's since 2026-11-13, ppc64le's since 2026-11-24, §5's qemu), a foreign-arch kernel under emu other than arm64's, riscv64's, s390x's, 32-bit arm's, ppc64le's and amd64's (arm64's since 2026-11-03, riscv64's since 2026-11-12, s390x's and arm's since 2026-11-13, ppc64le's since 2026-11-18, §12), vmware, and fs-verity on docker -- a stored tree runs on its composefs image on vm and emu since 2026-11-03, and by FUSE on chroot since 2026-11-12, no checkout made, with `(security (verity true))` checked file by file (§3.1); a foreign-arch userland runs on chroot since 2026-10-30, `(arch arm64)` translated by the host's qemu-user, rootless (§4.4);
  - the spec's keys and the CLI keeping their spelling: before 1.0 they may change, and the commit that changes one says so.
- **Packages a machine carries** are named in a `(build …)` file, not in the machine: a `run` step of `apt-get install -y network-manager bc` with `(network true)`, its result a stored image the machine names as its source, cached until the step changes (§3.6, J.6). Groups, `/etc/subuid` and the like are the image's, so a step that writes them makes them so; on a vm they are the guest's own in full. A tree shared into a machine keeps its mtimes, as `cp -a` does, so a build that trusts stamps from the host's tree needs its own clean in the machine.
- **The known candidates:** netcfgd's VM tier (§10.524 of its notes) can move `make vm`'s capability payload now, and its `vm-cluster`, `pppoe` and `wire` payloads onto segments. Its holder lifted the deferral on 2026-10-22, and by 2026-10-23 its `hwsim.sh` (27 checks), its systemd payload `sandbox_writes.sh` (31 of 31, once `/run` came as an initramfs leaves it) and its OpenRC payload (13 checks, under `(init "/sbin/openrc-init")`) run in hull vms, the first two never having run in this workspace before; what netcfgd names as materially better is `mac80211_hwsim` in a guest, since its `hwsim.sh` has never run in this workspace: a container shares the host's kernel, and cannot load a module into it, where a vm loads the same module into a kernel of its own; and its systemd and OpenRC payloads once the init hand-over is. Its wifi payloads keep the AP and the station in one guest, as hwsim's radios reach each other only within one kernel. **netcfgd's capability layer is tested with hull now, its word 2026-10-25:** its `tests/kernel/natcap` rig (40 checks, `2b94d13d` in its tree) drives hull across the three `(kernel "path:...")` kernels with the nft construct compiled out, and proved its fix that an optional action's failure no longer takes the plan with it — ingress shaping on a kernel with no `ifb` used to cost the interface its address and skip seven actions behind it. That rig exists because a hull vm can take a capability away and boot a kernel built without it. **netcfgd's next hull step is a multi-machine delegation rig, not an ssh one** (its `10.570`, its word 2026-10-25): several machines on one wire, which `(segments ...)` gives, where the hard part it names is relational verdicts -- this host handed out a prefix, that host configured from it -- and the vacuity trap that a machine which never reached its payload must not read as a pass, the same shape `hull stats --guest` closed on the timing side (§4.10). It measured that `hull segment NAME` carries `impair`, `tamper` and `inject`, which reaches DHCPv6-PD under loss and an RA or autoip against a tampered frame; and that `hull exec`'s per-machine exit status is the verdict handle that unparked the item, so it is netcfgd's own work now rather than waiting on hull. Whether the collector is `hull exec` on a named machine or each machine writing to a shared volume is its design to make. **Built and passing, netcfgd's word 2026-10-26:** `make hull-delegation` runs kea delegating a /56 to netcfgd's odhcp6c on one segment, a second apply deriving the LAN address from the prefix; `make hull-delegation-lossy` does the same under `(impair (pd (out (loss 0.3)) (in (loss 0.3))))` in the spec, the prefix still arriving -- the DHCPv6-PD-under-loss test netcfgd could not write before hull's in-spec impairment. Its collector is a verdict file with the payload always exiting 0, so a `(machines …)` sibling's non-zero exit does not take the rest with it and an absent machine reads apart from a failing one. It confirmed the impairment is real with a `(loss 1.0)` control that never completes, the `lost` count needing `hull segment NAME` to read (Appendix D); there was then no notice when an impairment was applied, and since 2026-10-27 `hull run` prints one on stderr for each link a spec impairs or tampers with. fuzznet's end-to-end NAT test (its sec 692) wants segments, gateways that are vms running nftables between them, and `tc netem` in the guests: fuzznet measured the last two in a hull vm at `4161c8a`, `nft add table` and `modprobe sch_netem` with a netem qdisc on the segment's `eth1`, both working. Its loss and attack matrix, by fuzzypickles' messages of 2026-10-23, wants impairment in the switch, changed during a run, and counts as its oracle: built that day (Appendix D), in netem's terms, on chroot and vm alike; a machine paused and resumed is `hull pause` and `hull unpause` since the same day (§4.10), and an impairment given in the spec since 2026-10-24. raidcfgd's two packaging checks exit 77 where there is no docker daemon or group, and ran whole in a hull vm, by its message of 2026-10-22; whether to port its `check-install.sh` is its holder's. bbq-predictor's `make check-boot` (its `39f075c`) bakes Devuan excalibur images with `hull build` again since the `/dev` fix (db523fc), by its message of 2026-10-23: it apt-installs an init, cron and a `.deb` whose postinst writes to `/dev/null` and copies it, the made file now empty and the postinst's `uid 997` owners right inside the step, with no docker. It now also boots those images as vms under their own init and sees the package's `bbq-predictor:bbq-predictor` owner given back in the guest, by its message of 2026-10-25 at hull `a1b6dd2` built from `git archive`: 22 of 22 checks including the owner's, under sysvinit and OpenRC, where the same check saw `root:root` at `f82403d` before `hull run` emitted the manifest's owners (§4.11). An independent reading, in its tree, of a check shown to fail. **fmake is the first adopter**, by its message of 2026-10-23 at its `68eb11a`: an optional tier running its suite's declared-interpreter half in `python:3.11-slim` on chroot, `(mutable overlay)`, `(network none)` and a read-only volume, as the user, which had run nowhere since Debian 13 has no 3.11. What it met, for the next adopter: an image may carry less than its name suggests, `debian:12` having no `python3` at all; a suite that must not reach the network asks `hull images` and skips naming `hull pull` rather than pulling; and `hull run`'s notices, the overlay's `emulated` among them, are on stderr and the machine's output on stdout, measured that day, so a caller reading `2>&1` meets them mixed. beerssh's `check-ci` builds in its runner's image under docker: a pulled image run as a chroot machine, as `hull build`'s steps run, is the shape that would replace it, and it has not been tried against that image.

---

*Prior art gratefully studied: podman/crun (rootless model), Kata Containers (VM-as-OCI-runtime), Incus (unified container/VM UX), systemd-nspawn/vmspawn, OSTree/Nix (CAS), composefs/EROFS (mounting), Firecracker/cloud-hypervisor (microVMs), Lima (host-VM bridging), Vagrant (VM ergonomics).*

---

# Appendix A — Manifest schema (v1)

A manifest is the canonical description of a filesystem tree. Its identity is `sha256(canonical encoding)`; that hash is what refs point at, what signatures cover, and what build caching keys on.

## A.1 Two representations, one identity

- **Canonical form:** a canonical s-expression (§4.1), Rivest's SPKI encoding — every atom written as its decimal byte length, a colon and the bytes (`4:root`), lists in parentheses, and no whitespace or other syntax at all. This is what gets hashed, stored, and signed. Hashing a text format usually means litigating whitespace and key order forever; this one has no whitespace, and the rules below fix everything else, so a value has exactly one encoding:
  - the entries of a record are sorted bytewise by key, and a key appears at most once; the entries of a list (`(ports (port …) …)`, the manifest's `entries`) keep their order, which the schema fixes where it matters — A.2 sorts entries by path;
  - an integer is decimal ASCII with no leading zeros and no `+`, so a mode is `3:493`, never `#o755`;
  - no floats, no display hints (Rivest's `[type]` prefix), and no timestamps except where specified;
  - atoms carry no type: the symbol `ns` and the string `"ns"` encode identically as `2:ns`, and so do `true` and `"true"`. The readable form parses to the canonical one with no help, but rendering canonical back to readable needs the schema, which says which fields are strings.
- **Human form:** `hull manifest show <ref>` renders a lossless s-expression form for eyeballs and diffs. That form is a *view*; editing it and running `hull manifest compile` produces a new canonical manifest with a new identity. Nothing ever mutates in place. An atom that is not printable UTF-8 — an xattr value, say — is shown as hexadecimal between `#` signs (`#7b22…#`), Rivest's own notation for it, so the view stays lossless.

## A.2 Structure

**The manifest is described in situ, decided 2026-10-09: `manifest/manifest.situ` is the definition, and this section is its summary.** It closes the open item in §3.12 for the manifest. The schema states the canonical bytes exactly, and `make test` holds it to `manifest/manifest.vectors`, which it must accept, and `manifest/manifest.refused.vectors`, which it must refuse. Nothing is generated from it yet; hull's reader walks a manifest through `sexpr/` until a consumer needs accessors.

A manifest in its readable view (A.1), entries in canonical order:

```
(manifest
  (arch "amd64")                        ; one arch; multi-arch is a ref-level index
  (entries                              ; sorted by path, bytewise
    (entry (kind dir) (mode 493) (owner root) (path "usr"))
    (entry (kind reg) (mode 493) (object #e3b0…#) (owner user)
           (path "usr/bin/python3") (size 12345)
           (xattrs ("security.capability" #0100…#))))
  (provenance …)                        ; optional, outside the build cache key (A.5)
  (runtime (cmd "python3") (workdir "/srv"))    ; optional (A.4)
  (schema 1)
  (stats (file_count 2) (object_count 1) (total_size 12345)))  ; advisory, verified on import
```

An `entry` holds, in canonical order:

| Key | When | Holds |
|---|---|---|
| `dev` | `kind dev` | `(major n) (minor n) (type b\|c)`: recorded always, materialized only on VM backends (the matrix rejects it on ns) |
| `group` | `kind hardlink` | a group id; entries sharing one are one inode |
| `kind` | always | `reg`, `dir`, `symlink`, `hardlink`, `fifo` or `dev` |
| `mode` | always | permission bits only, in decimal: 0755 is `493`; the file type is `kind` |
| `object` | `kind reg` | the content's sha256 in the object store, as its 32 bytes |
| `owner` | always | `root`, `user`, or `((gid n) (uid n))`: an ownership *class* (A.3) |
| `path` | always | relative, no leading `/`, NFC-normalized UTF-8, `/` separated, no `.` or `..` |
| `size` | `kind reg` | bytes, so a planner need not open the object |
| `target` | `kind symlink` | the link's target, as written |
| `verity` | `kind reg`, where enabled | the object's fs-verity digest, as its 32 bytes (A.6) |
| `xattrs` | optional | `(name value)` pairs sorted by name; `user.*` and `security.*` only |

**What situ states and what hull checks.** Canonical form fixes each record's order, so the schema spells it directly: a required entry is its fixed opening bytes, `preamble u8[7] = "(4:arch"`, and an optional one is chosen by peeking at the four bytes after it, `(` with the key's length and first letter. Keys out of order, a missing required entry, a kind or owner not in the list, a digest not 32 bytes, `schema` other than 1 and any whitespace all fail where the bytes stop matching. What the schema cannot say, hull checks after it: that entries are sorted by path with no path twice and pairs sorted by name, the second column of the table above, and that a number is minimal decimal digits and a path is well formed. Atoms are untyped (A.1), and situ cannot yet read a decimal number whose width a field gives (situ finding 13), so numbers are framed as atoms.

Deliberate omissions: **no mtimes** (normalized to epoch 0 on commit — timestamps are the classic reproducibility leak; software that needs real mtimes gets them in the writable layer), **no whiteouts** (no layer stack to punch holes in), **no uid/gid numbers in the common case** (see A.3).

## A.3 Ownership classes

Raw numeric uids are what make Docker images awkward under rootless and across backends. Manifests therefore store an ownership *class*, resolved at mount/materialize time per backend:

- `(owner root)` → root-in-machine (subordinate uid 0-mapping on ns; real uid 0 in VMs),
- `(owner user)` → the machine's default unprivileged user,
- explicit `(owner (gid n) (uid n))` → preserved verbatim for images that need real multi-user layouts (recorded as-is; ns backend maps through the subordinate range).

OCI imports map `0:0 → root`, the image's configured user → `user`, everything else → explicit. Round-trip to OCI is lossless. **A tar's commit the same, since 2026-11-20:** it took uid 0 alone for root, so a file of root's in another group -- `/etc/shadow` in `shadow`, `/var/log` in `adm` -- lost its group in the store, found by writing a rescue system's tar to a disk (§3.13); the class root is 0:0 now, as a pulled layer's already was (`store/unpack.c`).

## A.4 RuntimeDefaults

The OCI config-blob equivalents, overridable by `hull.conf`, every one optional: `(cmd word…)`, `(entrypoint word…)`, `(env (NAME value)…)`, declared `(ports "80/tcp"…)` and `(volumes "/data"…)` (advisory, in OCI's own spellings so a round trip is lossless), `(stop_signal name)`, `(user name)` and `(workdir path)`. Kept in the manifest so `hull run <ref>` with no spec file behaves like `docker run`.

## A.5 Provenance

Audit trail, excluded from the identity hash's *cache-key view*: `(oci (digests …) (registry …))` for pulled images, in OCI's digest spelling; `(build (inputs hash…) (parent hash) (step …))` for built ones, the step being its own s-expression (Appendix E); and `(builder version)` always — **since 2026-10-23 on every manifest hull writes, a plain `hull commit`'s too, and naming the commit hull was built from**, `hull 0.1 (f48d7c28516b)`, as `--version`'s third line does, `-dirty` where the tree had changes and `unknown` from a build that does not write it, so a stored image says which hull made it for as long as it lasts; asked by netcfgd, whose images outlive the session that made them. A commit had none at all before. Excluded from cache keys so that re-pulling the same content from a mirror doesn't invalidate builds — two manifests with identical entries have identical *content identity* even if provenance differs. (Concretely: the manifest hash covers everything; the build cache keys on `sha256(entries + runtime)` only.)

## A.6 Verity binding

When fs-verity is enabled, each `reg` entry additionally carries the object's verity digest as `(verity …)`, and the composefs image generated from the manifest pins those digests (built 2026-11-03 with the image deriving them and the field unwritten, §3.1) — the kernel then refuses tampered objects at read time. A signed manifest therefore transitively signs every byte of the tree, per-file, which per-layer OCI signing cannot express.

---

# Appendix B — Guest agent & vsock protocol (v1)

The agent is what makes `exec`, `logs`, and `stop` identical across backends. It is a single static binary (~200 KB, no libc dependency — musl or pure syscalls), shipped inside the Hull release, injected read-only into the guest (virtiofs share on vm/emu micro profile; seed ISO on full-profile/VirtualBox boots), and run as PID 1.

## B.1 Boot sequence (vm)

1. Kernel boots with `init=/hull/agent`, cmdline carries: vsock CID, share tags, machine id.
2. Agent mounts `proc`, `sys`, `dev` (devtmpfs), the rootfs virtiofs share (ro) and the `upper` share (rw); assembles overlayfs; `pivot_root`.
3. Applies MachineSpec (received in step 5 — mounts that depend on it are deferred): env, workdir, hostname, uid/gid, rlimits.
4. Listens on **vsock port 1** (guest-side listener; host connects — the host is always the initiator, the guest never dials out).
5. Host connects, `hello` exchange, host sends `spec`, agent finishes setup, replies `ready`.
6. Host sends `start`; agent forks the workload, becomes its reaper, and streams stdio.

Target: steps 1–6 inside the 100–300 ms boot budget. On full-profile and virtualbox/vmware-engine boots the same agent runs as a systemd unit or init drop-in from the seed ISO; everything from step 4 on is identical. Under emu the sequence is unchanged (virtio-serial replaces vsock where vhost-vsock is unavailable).

## B.2 Transport & framing

One vsock connection is the control plane; there is exactly one, and the agent drops any second connection attempt (single-controller invariant — vsock is host↔guest only, so no further authentication is needed; the host side of the socket is the Hull process that owns the VM).

**A second controller after the first has gone**, under `(on_disconnect keep)`, is believed only with the token the first gave with `start` (§4.11): the invariant is one controller at a time, and the token is what makes the next one the user's.

Framing: `u32 length ‖ canonical s-expression` (A.1). A canonical s-expression delimits itself, so the length is not needed to parse; it is there so the receiver can refuse an oversized message before reading it. **The length is big-endian, and a body holds at most 1 MiB, decided 2026-10-09:** under the emu class the host and guest can be different architectures, so native order would be a different number at each end, and refusing an oversized message needs a number to refuse above. What a body holds is `agent/protocol.situ`'s (B.3). A message that breaks either rule, or whose body is not one canonical s-expression, ends the connection: a reader that has lost a frame boundary cannot find the next one, and the protocol does not try. Every message: `(<type> (ch <n>) …)`. Channel 0 is control; each exec/log stream gets its own channel id allocated by the host. Data frames carry raw bytes, which a length-prefixed atom holds as they are with no escaping: `(data (buf <bytes>) (ch <n>) (fd 1|2))`, entries in canonical key order. Flow control: per-channel credit windows (`(credit (bytes <n>) (ch <n>))`) so one chatty exec can't starve the control channel.

The framing is generated by situ from `agent/message.situ`: its frame layer turns the byte stream into whole messages and its build layer writes one. `agent/framing.c` adds what the schema cannot say. A length above the maximum is refused the moment its four bytes arrive, because situ's reader does not apply the schema's `[max]` while waiting: given a buffer larger than the largest message it waits for the body, and once that arrives it hands out a message its own schema rejects. That went to situ as its finding 12. Every message situ hands out is validated, and its body opened with sexpr/'s canonical reader before a caller sees it; the writer refuses a body that is not one canonical s-expression, where the fault is still the sender's to see. `test/framing_test.c` runs 58 cases: arrival byte by byte, two messages in one push, the maximum and one byte over (in a buffer exactly that size and in a larger one), a length that would wrap, five malformed bodies, and writing then reading back. Sabotage in a scratch copy fails the cases aimed at the early length check, the body parse, and each of the writer's two checks. Removing the `validate` of each message leaves the suite green, since the early check always fires first; it stays as a second witness to situ's `[max]`.

## B.3 Message set (v1, complete)

**The messages are described in situ, decided 2026-10-09: `agent/protocol.situ` is the definition, and this table is its summary.** It closes the open item in §3.12 for the protocol. A message is a record like any other (A.1), `(type (ch n) …)` with its entries in canonical order, and the schema spells each type the way A.2 spells a manifest: required entries are fixed opening bytes, optional ones are chosen by a peek, and the type itself by the four bytes after the `(`. The two directions are two vocabularies, `host_message` and `agent_message`, since `hello` and `data` carry different entries each way. `make test` holds it to `agent/protocol.vectors`, every type in the direction that sends it, and `agent/protocol.refused.vectors`. The agent and the qemu engine (§4.11) speak it, each validating what it reads with the C situ generates from it, for its direction.

| Host → agent | Agent → host | Purpose |
|---|---|---|
| `(hello (ch 0) (features name…) (proto n))` | `(hello (agent_version v) (ch 0) (features name…) (proto n))` | version/feature negotiation; lowest common `proto` wins |
| `(spec (ch 0) (machine …))` | `(ready (ch 0))` / `(error (ch n) (reason r))` | apply the resolved `hull.conf` before start |
| `(start (ch 0) (token t))` | `(started (ch n) (pid n))` … later `(exited (ch n) (code n) (signal n))` | run the workload; the token is what a later host resumes with |
| `(resume (ch 0) (token t))` | `started`, the workload's output since the last host went, and `exited` if it has ended | a host after the one that went, under keep (§4.11) |
| `(exec (argv word…) (ch n) (cwd p)? (env (NAME v)…)? (tty false\|((cols n) (rows n))) (user u)?)` | `started` / `exited` on that channel | `hull exec` |
| `(data (buf bytes) (ch n) (fd 0))` / `(eof (ch n))` | `(data (buf bytes) (ch n) (fd 1\|2))` / `(eof (ch n))` | stdio streaming |
| `(winch (ch n) (cols n) (rows n))` | — | tty resize |
| `(signal (ch n) (signal name))` | — | forward a signal: channel 0 to the workload, any other to its exec |
| `(sub (ch n) (since t)? (what logs\|stats))` | `data` / `(stats (ch n) (cpu n) (io n) (memory n))` | the guest's own view; `(what stats)` is written, `hull stats --guest` (§4.10), while `hull logs` stays the core's |
| `(stop (ch 0) (timeout_ms n))` | `exited`, then `(bye (ch 0))` | graceful stop: signal → wait → report; host kills the VM after `bye` or timeout |
| `(ping (ch 0))` | `(pong (ch 0) (uptime n))` | liveness; host declares the VM wedged after N missed pongs and falls back to hypervisor kill |
| `(credit (bytes n) (ch n))` | `(credit (bytes n) (ch n))` | per-channel flow control (B.2) |
| `(connect (ch n) (port n) (proto udp)?)` | `started` / `error`, `data` and `eof` as for `exec`, then `exited` | a forwarded port's connection to the machine's own address (§4.11); with `proto udp`, one client's datagrams, a `data` each, on no credit |

`?` marks an optional entry. Control messages are on channel 0 and the schema says so: `hello`, `spec`, `start`, `stop`, `ping`, `ready`, `bye` and `pong` carry the fixed bytes `(2:ch1:0)`. `exited` always carries both numbers, the signal 0 when none ended the process, so that `hull run; echo $?` can be exact. What the schema leaves to the agent and the host: that a channel was allocated, that credit is not exceeded, and that numbers are minimal decimal (situ finding 13, as in A.2).

Unknown message types are answered with `(error (ch n) (reason unsupported))` rather than dropped — that plus `hello`'s features is the whole forward-compatibility story. The schema frames an unknown type whole, as an atom and a run of forms, so it can be answered rather than lost with the connection. No dynamic protocol negotiation beyond this; v2 bumps `proto`.

## B.4 Failure semantics

- Agent crash ⇒ PID 1 dies ⇒ guest kernel panics ⇒ hypervisor reports exit ⇒ host surfaces "machine died: agent" with the last log tail it had streamed. Nothing hangs.
- Host process crash ⇒ vsock closes ⇒ agent's policy is spec-driven: `(on_disconnect stop)` (default: workload is torn down, mirroring ns-backend child-process semantics) or `keep` (for systemd-managed machines that should survive a CLI restart and be re-adopted via `hull attach`).
- Exit codes are reported exactly (code + signal), so `hull run; echo $?` is backend-identical — this is a conformance-suite assertion, not a hope.
- **An exec the agent never says the end of does not hold the core, since 2026-11-02.** Closing a stream -- its client gone, a `hull ssh` or `proxy-ssh` killed -- sends the agent a kill and waited, without a bound, for the stream's end before joining its deliverer. Found on a host at load 80: the qemu suite's `script` around `hull ssh` timed out, the kill went unanswered, and the core's main thread sat in `qemu_stream_close`'s join for good, deaf to SIGTERM, its vm and passt left behind; a backtrace showed the deliverer in its wait for an end. The end is now waited for ten seconds, as `answered` waits for a start, and a stream not ended by then is let go of as lost, its forwarded socket shut, as a machine gone lets go of every stream. Why the agent did not answer that kill is not known: not reproduced on demand, the load being what made it.

---

# Appendix C — Two open questions, resolved into proposals

**Chunked pull (was §11.6a).** Adopt content-defined chunking (casync/FastCDC-style) as a *transport* option: `hull push --chunked` uploads a chunk index alongside the OCI export; `hull pull` with a warm store fetches only missing chunks and reassembles objects locally. Falls back transparently to plain OCI layer pull against dumb registries. The CAS is unchanged either way — chunking never leaks into the store format.

**Built 2026-11-12, the first step, at the grain of objects: `hull push --objects REF IMAGE` and `hull pull --objects IMAGE [REF]`.** Beside the image `hull push` makes, the tree is published under the tag with `.hull` added, as an OCI image manifest of `artifactType` `application/vnd.hull.tree.v1`: its config the tree's canonical manifest (`application/vnd.hull.manifest.v1`, its digest the manifest's hash), its layers the tree's objects, each a blob of its raw bytes (`application/vnd.hull.object.v1`, or `.executable.v1`), so that a blob's digest is the object's name in the store. Nothing of hull's own is on the wire: blobs and a manifest, as any registry keeps them, a docker client pulling the image beside as before. A registry dedups blobs, so a new version sends only the objects the last did not have, each asked for with a HEAD first; `hull pull --objects` fetches the manifest, holds it to its digest, fetches each object the store lacks, holds each to its digest, checks every object the manifest names is then in the store, and stores the manifest under REF -- and where the registry has no `.hull` tag, pulls the image instead, saying so. **Decided from the aims:** objects whole rather than chunks, since a store already names them so and a registry already dedups them, with no index of hull's to keep; raw rather than compressed, so that the blob's digest is the object's own. The cost is a request per object the store lacks, and an uncompressed first push. **Measured** in `test/pull_test.sh`: a tree pushed by objects, a second version with one file changed sending 1 object of all, a store holding the first fetching 1, the tree it stores the one committed and its materialized tree the same, and an image with no `.hull` tag pulled as an image; **sabotage,** the pull fetching objects the store has: the case fails. **Chunks within a file, since 2026-11-13:** an object of 4 MiB or more goes as its chunks, cut by the same gear hash as a pack's recipes but coarser, 512 KiB to 4 MiB, about 1.5 (`hull_chunk_length`), each a blob of `application/vnd.hull.chunk.v1` (or `.executable.v1`) annotated `vnd.hull.object` with the object's digest, in order, so a large file changed in one place sends the chunk or two it falls in. The manifest is the index: nothing else of hull's is on the wire. `hull pull --objects` seeds casync's way, from what the store already has: where REF named a tree before, the object at the same path in it is cut the same way, and each chunk it holds is copied from it rather than fetched, as is a chunk fetched earlier for the same object (a disk image's runs of zeros); each fetched chunk is held to its digest and the object made to the object's. **Decided from the aims:** chunks coarser than a pack's, since each costs a request where a pack's cost 17 bytes, a 1 GiB file about 700 of them; seeding by the ref's last tree and by path, as packs do, rather than a chunk index of the whole store, which hull would have to keep; the counts said in blobs, a chunk being one. The cost: a manifest grows by a layer per chunk, about 250 bytes, so a registry's 4 MiB manifest limit is reached near 25 GiB of large files in one tree. **Measured** in `test/pull_test.sh`: an 8 MiB file of random bytes, one byte changed, sends 1 of 8 blobs and a store holding the last version under the ref fetches 1, a store without fetches all 8, and the file made is the one pushed byte for byte; **sabotage,** the pull never using a chunk it holds: the case fails.

**Secrets (was §11.6b).** Never in env by default. `(secrets …)` maps names to sources (`file:`, `age:` encrypted file, `exec:` command output); Hull materializes them at start into a machine-private tmpfs (`/run/hull/secrets/<name>`, mode 0400) on every backend — tmpfs via bind on ns, via the agent on VMs — and they are excluded from `hull commit` by construction since tmpfs never touches the writable layer. Env injection remains available per-secret via `(expose env)` with a warning, because pragmatism.

---

# Appendix D — Multi-machine networking

A multi-machine file defines a **segment**: a private L2/L3 scope where machines reach each other by name. The spec is backend-neutral; each backend implements it differently but observably identically.

```scheme
(machines
  (web (source "…") (ports (port (host 8080) (guest 80))))
  (db  (source "…")))            ; no host ports: reachable only inside the segment
```

Semantics, tested by the conformance suite: every machine resolves every sibling by name (`db` → its segment IP); DNS is served by Hull itself (a stub resolver injected via `/etc/resolv.conf`), not by patching `/etc/hosts`; only `ports`-declared endpoints are reachable from the host; nothing in the segment is reachable from the LAN.

Per-backend mapping: **ns** — one shared user network namespace per segment (pasta attached once), machines join it, DNS stub listens inside. **vm** — one vhost-user/user-net virtual switch process per segment, VMs attach as NICs; the same DNS stub listens on the switch. **emu** — the same virtual-switch mechanism as vm (the switch doesn't care whether its NICs' guests are accelerated); the virtualbox engine maps segments to VirtualBox internal networks. Mixed-backend segments (web on ns, db in vm) are explicitly supported — this is the payoff of the whole design: each machine on the backend its test needs, a kernel of its own only where one is wanted — implemented by bridging pasta's segment socket to the VM switch.

Cross-file/segment communication is out of scope: publish a port. That rule is what keeps the model auditable.

## Built: segments on the core's switch, since 2026-10-22

What is written is the layer beneath the design above, which netcfgd's VM tier and fuzznet's NAT test needed first, with sibling names laid over it.

- **The key:** `(segments "wire" …)`, up to eight, a NIC each after the uplink's, so `eth0` stays passt's or pasta's and the first segment is `eth1`; under `(network none)` the first segment is `eth0`. Each NIC's MAC is qemu's prefix and FNV-1a over the machine's §8.1 address, the segment and the NIC's place, so no two machines share one.
- **Named per user, not per file** (decided 2026-10-22 in the implementing session, the holder's to overturn): a file's own segment would join two runs of one file onto one wire. A runner that may run twice names its segments per run.
- **The switch is the core's**, `core/segment.c`: a learning switch per segment, one thread, each port a stream socket pair framed as qemu's `-netdev stream` (a 32-bit length, then the frame). A stream so that a closed end is a port gone. A port whose socket is full is given nothing more until it drains, so a guest that stops reading drops only its own frames. No path is named, so no other user can join.
- **Per engine:** qemu takes a port through the `segment` host op. chroot's init makes a tap per segment in the machine's namespace and forks a relay that frames between tap and port, and dies with the machine. Rejected: handing the tap to the core, as the design had it; the relay keeps the switch unchanged. docker (since 2026-11-13): hull-agent, run by `docker exec` as the container's root with `NET_ADMIN` and `/dev/net/tun` in the bounding set only, takes the ports by `SCM_RIGHTS` and makes the taps (`engine/nic.c`, shared with chroot); the image's entrypoint is held by `hull-agent wait-nics` until they exist. The workload holds no capability; siblings go into docker's `ExtraHosts`, `.1` into `Dns`, IPv6 on where a segment has it. Docker had been kept off segments by the holder on 2026-10-28, for the cost of a second implementation; this way is the same switch, so `impair`, `tamper`, capture and `.1` hold.
- **Refused beside segments:** `(on_disconnect keep)` (the switch goes with the core) and `(network host)`.
- **Capacity:** 256 machines a segment, 256 a file, 512 for the core.
- **A whole file** is `hull run` on a `(machines …)` file with no NAME (§4.8); `(after …)` and `(ready …)` order the start (§4.8, J.1).

### Addresses and names (opt-in, since 2026-10-27)

- **By a subnet on the segment:** `(segments (wire (subnet "10.99.0.0/24") (subnet6 "fd42:99::/64")) "raw")`. Either or both; a bare name stays self-addressed with no names (netcfgd's rigs). IPv4 prefix 8 to 29 (J.1). Refused at plan: two subnets for one segment, overlapping subnets, a segment addressed in one machine and bare in another, more machines than the subnet holds.
- **Drawn, so stable across runs and engines** (`plan/names.c`, over the whole file): `base + 2 + FNV-1a(id "/" segment) mod (size - 3)`, IPv6 the same 64 bits wide past `::1`; on a clash the id sorting first keeps it and the next takes the next free host. Each plan gets `(names (SEGMENT (address A) (hosts (ID A) …) (prefix N) …))`, with `address6`/`hosts6`/`prefix6`, `advertise`, `gateway` where set.
- **Hull owns the NIC's address:** chroot's init and the vm's agent set it and bring the NIC up, IPv6 with `IFA_F_NODAD` (`engine/ip6.c`) since a tentative address cannot be bound at once. A vm's agent configures `eth0` as passt's only where the kernel line says `hull.passt=1`.
- **`/etc/hosts` is bound over the tree's**, `ADDRESS ID ID.hull` for every machine on the segment, so a read-only root takes it and a static program reads it. A tree used in place with no `/etc/hosts` is refused rather than written to. On chroot the file is made in the overlay's upper before mounting, so `/etc` is not copied up with an owner the namespace cannot map.
- **`resolv.conf`** names the `.1` (or `::1`) of each addressed segment, at most three, `search hull`, `options edns0` -- for every machine on an addressed segment (the holder's word, 2026-10-29), except one on a bridge its owner named.
- **Two files on one addressed segment meet in the switch:** it refuses another id holding an address already held, or a second subnet, and the run fails before the machine does.

### Hull at `.1` and `::1`, in the switch

- **ARP / neighbour solicitation** for `.1`/`::1` (and hull's link-local `fe80::68:75ff:fe6c:6c01`) answered with hull's MAC `02:68:75:6c:6c:01`, locally administered. A bare segment has no `.1`.
- **DNS over UDP and TCP** (RFC 7766, 64 connections): `ID` and `ID.hull` A/AAAA, PTR for the subnet's reverse names, NXDOMAIN for others of the subnet or under `.hull`, TTL 5 s. Answers from live ports first, then from the hosts each plan carries, so a sibling not yet started is named.
- **Asked on:** anything else goes to the host's resolvers in `/etc/resolv.conf`, IPv4 and IPv6, re-read per question; 256 waiting at most, 5 s each. A UDP answer past one frame goes as IP fragments over IPv4, with TC over IPv6; a truncated answer to a TCP question is asked again over TCP by a worker thread (since 2026-10-31).
- **A `(network none)` machine is not asked on for**, decided from the aims: REFUSED, since DNS would be a way out of a machine that asked for none -- unless a segment it is on is its gateway.
- **Ping** to `.1`/`::1` is answered, through the asker's own link, so `impair` and `(down true)` show in it.
- **`.1`'s frames are a situ description**, `core/frame.situ` (the holder's asking, 2026-10-30): every frame read from a machine is validated before a field is read, and sums are checked (IPv4, TCP, UDP where sent); a bad one is not answered. DNS records are still composed in C. Held by `core/frame.vectors`, `core/frame.refused.vectors` and `core/frame.situ.map`.
- **For an adopter:** a NAT or passt machine on an addressed segment now asks DNS across its segment's link, so impairment, tamper or `(down true)` there reach its DNS too.

### IPv6 router advertisements, a gateway

- **`(advertise true)`** beside a /64 `subnet6`: router solicitations are answered from hull's link-local address with the prefix for SLAAC, `::1` as RDNSS, `hull` as DNSSL, router lifetime 0 so no machine takes a default route from it. Opt-in because netcfgd-like software runs its own radvd, and two advertisers are two routers. A machine forwarding IPv6 needs `accept_ra` 2.
- **`(advertise_every "30s")`** (needs `advertise`) sends them unasked to `ff02::1` at exactly that interval, the least any machine asks; opt-in and unjittered so a test's ordering stays its own and reproducible. Rejected: RFC 4861's 200-600 s default and its jitter.
- **`(advertise_lifetime "90s")`** (needs `advertise`) sets the prefix's lifetimes, else for ever.
- **`(gateway true)`** beside a subnet: a `(network none)` machine gets a default route via `.1`/`::1`, and the switch starts a passt of the port's own to carry what goes beyond. One passt per machine because passt serves one guest. A machine with NAT, passt or a bridge keeps its own way out and gets no route. Frames to `.1`'s MAC for a sibling, link-local or multicast are dropped.
- Any machine asking `advertise`, `advertise_every`, `advertise_lifetime` or `gateway` makes it the segment's.

### Impairment in the switch (since 2026-10-23)

Each port has `out` (what its machine sends, applied entering the switch) and `in` (what it is given, applied leaving), each in **netem's terms and order** (tc-netem(8)) so a profile means what it means in netem:

| Key | Meaning |
|---|---|
| `loss` | at random; `(correlation N)` ties it by a two-state chain, not netem's mix |
| `gemodel p r 1-h 1-k` | Gilbert-Elliott, netem's defaults |
| `duplicate`, `corrupt` | a copy; one payload bit flipped past the Ethernet header |
| `delay`, `jitter` | ms; `(distribution uniform\|normal\|pareto)`, `(correlation N)` |
| `reorder`, `rate`, `limit` | overtaking; bits a second; frames held, 1000 by default |
| `mtu`, `down` | not netem's: a frame too long dropped; a cut |
| `seed` | splitmix64, mixed with machine id and direction: same frames, same fates |

Rejected: netem's correlation mix for loss, which narrows draws toward a half and stops a correlated loss. Rejected as the mechanism: VDE's wirefilter (unseeded, a process per link, a package) and netem (needs `sch_netem` and an interface hull's segments are not).

In the spec (since 2026-10-24), applied from the machine's first frame; `hull run` names each impaired or tampered link on stderr:

```scheme
(machines
  (phone (source "dir:./rootfs") (backend chroot) (network none) (segments "mobile")
         (impair (mobile (out (gemodel (p 0.01) (r 0.3)) (delay 80) (jitter 30) (seed 7))
                         (in (rate 2000000) (limit 200)))))
  (server (source "dir:./rootfs") (backend chroot) (network none) (segments "mobile")))
```

### During a run: `hull segment NAME …`

| Command | Does |
|---|---|
| `hull segment NAME` | prints each port's counts each way: offered, passed, `lost`, `too_big`, `overflow`, `full`, `duplicated`, `corrupted`, `matched`, `tampered`, `replayed`, `injected`; a gone port's totals kept as `NAME (gone)` while the segment lasts |
| `impair MACHINE\|all in\|out\|both KEY=VALUE…` | replaces that direction's impairment; a machine's own outranks `all`; a later joiner takes `all`'s |
| `tamper MACHINE\|all in\|out\|both KEY=VALUE…` | also a spec key `(tamper (SEGMENT (out …) (in …)))`: `match "OFFSET:HEX"` in the payload, then `drop`, else `rewrite` with `set`, else `flip`; `replay` `copies` `every` ms. Run before the impairment |
| `inject MACHINE\|all frame=HEX\|size=N [count=N] [every=MS] [seed=N]` | the switch puts forged or flood frames in, bypassing impairment, counted `injected`; up to sixteen a segment; `count=0` removes |
| `capture MACHINE\|all in\|out FILE [frames=N]`, `capture stop` | pcap 2.4, ns times; `out` before tamper and impairment, `in` after; one a segment; 10,000 frames by default, a million at most; file opened as the user, never through a link |

Inject and capture are runtime only: they are the switch acting or a question asked, not a property of a link. A segment with no machine is refused. The core checks every entry (probabilities 0 to 1, jitter at most delay, the `"OFFSET:HEX"` shape); the protocol forms are in `core/frontend.situ`. Pausing a machine is `hull pause` (§4.10).

Multi-machine files can also arrive via the **compose dialect** (§9): a `docker-compose.yml` compiles to exactly these segment semantics — services become machines, compose networks become segments — so entrenched compose setups get mixed-backend segments and ingress identity without rewriting their file.

The section as it stood on 2026-12-01 -- the measurements, the faults that shaped it and the reasoning in full -- is in `doc/journal.md`, *Appendix D as it stood, 2026-12-01*.

# Appendix E — Build-step sandbox contract

Sound caching (§3.6) requires that a step *cannot* read anything outside its declared inputs. The contract:

- The step's mount namespace contains exactly: the parent manifest's tree (ro, composefs), the step's scratch overlay (rw), declared `copy` inputs (ro, bind-mounted from a content-hashed staging snapshot — the build hashes inputs *before* mounting, so mid-build edits of `./src` can't tear a step), `/proc`, `/dev` minimal, tmpfs `/tmp`.
- **Network is off by default.** A step that fetches (`apt-get`, `pip`) declares `(network true)`, which does two things: allows pasta attachment, and *demotes the step's cache entry to time-bucketed* (`(refresh "7d")` default, configurable) since network steps are inherently unreproducible. The doc-level advice: fetch in few `(network true)` steps, build in pure ones.
- Environment is scrubbed to a fixed allowlist plus declared `env`; no host uid leakage (steps always run as manifest-`root` in a userns); clock is real but `SOURCE_DATE_EPOCH` is set for toolchains that honor it.
- Output normalization on commit: mtimes → epoch (A.2), stable file ordering, `/tmp` and declared `discard` paths dropped. Result: pure steps are bit-reproducible in practice, and `hull build --check` (build twice, compare manifest hashes) is the reproducibility test.

Builds run on the ns backend by default but honor `(backend vm)` per step — needed when a build step must load kernel modules or exercise /dev, and otherwise identical thanks to the same contract applied via the agent.

# Appendix F — Guest kernel pipeline (vm backend)

The bundled kernel is the vm backend's biggest liability (§11.1); this is the containment plan.

- **One kernel, tiny config:** latest LTS, `microvm` defconfig-derived: virtio-{fs,net,vsock,blk,rng}, overlayfs, EROFS, cgroups, seccomp, every driver it boots with built in, and modules of its own for what a workload loads (the plan said `CONFIG_MODULES=n`, "no module loading means a whole attack class gone"; left 2026-11-08, below, since in a vm the boundary is KVM and a module loaded in a guest can harm only that guest), no graphics/sound/USB/legacy. Target < 5 MB compressed, boot-to-init < 50 ms.
- **Reproducible build:** kernel + config + toolchain pinned in a lockfile; CI rebuilds bit-identically and signs the artifact; the kernel ships inside the Hull release archive, versioned with it (no separate download, no TOFU).
- **CVE response:** subscribe to the LTS stable queue; a kernel-only patch release channel (`hull self-update --kernel-only`) decouples security updates from feature releases. Because the config is tiny, the honest expectation is that most kernel CVEs don't apply — each advisory gets a public applies/doesn't-apply note.
- **Escape hatches, in order of preference:** `(kernel "path:./bzImage")` (bring your own), `(kernel image)` (the image ships `/hull/kernel`, for kernel-testing workloads — this is also how you run a *different kernel version per machine*, something Docker structurally cannot do), and the vm `full` profile for full-distro kernels.
- Non-goal: general module support in the microVM kernel. A workload needing arbitrary modules is a full-VM workload; the matrix says so.

**hull's own kernel, built 2026-11-03: `make kernel`, `(kernel hull)`** -- this appendix's aim, the holder having said the same day that hull may build downloaded source where it is core, a kernel especially. Linux 6.12.107 (6.12.118 since 2026-11-21, below), its tarball checked against the sha256 kernel.org signs (the Makefile's `KERNEL_SHA256`), `tinyconfig` with `kernel/common.config` and `kernel/x86_64.config` merged (one file until 2026-11-08, split with arm64's below, the merged x86 `.config` byte for byte the same), every driver a hull vm uses built in: virtio over PCI and over MMIO, a microvm having no PCI (§4.11), the console, 9p, vsock, `virtio_net`, `virtio-rng`, ext4, overlay, erofs, tmpfs, the namespaces and cgroups a workload asks for, and ACPI. The build stops where an option of the fragment did not take, which `merge_config.sh` only warns of: erofs's first did not, its menu, `MISC_FILESYSTEMS`, being off. ACPI is the one learned by booting: without it the agent's power-off halted the guest and qemu ran on until killed. It is `vmlinuz-hull` beside hull, as the agent is, about 2.4 MB against Debian's 12 MB, built in about five minutes here; `(kernel hull)` boots it, with its own modules since 2026-11-08 (below). **Measured:** a machine on it to its end in about 1.55 s against 2.75 s on the host's Debian kernel, two runs each; in `test/qemu_test.sh`, where it is built, a run to its exit status with a `/proc/version` that is not Debian's, and, always, a hull with no kernel beside it refused naming `make kernel`. **Sabotage:** the choice ignored failed both. **The default since 2026-11-09:** `bundled` boots it wherever it is built, and the host's or the fetched kernel only where it is not or under `(profile full)`, which keeps every module of the host's for a workload wanting one outside hull's set (below; §4.11). **Not yet:** the CVE pipeline above.

**Its stable queue, since 2026-11-21: `make kernel-check`** (`tool/kernel_stable.py`), the CVE response's "subscribe to the LTS stable queue" made a command. It reads kernel.org's `releases.json` for the newest release of the pin's series and `sha256sums.asc` for its digest, the signature checked by `gpgv` against `kernel/autosigner.asc`, the Kernel.org checksum autosigner's key, held to its fingerprint `B8868C80BA62A1FFFAF5FDA9632D3A06589DA6B1`; exit 0 where the pin is the newest and its digest the signed one, 1 with the two Makefile lines that move it, or where the series has ended, 2 where kernel.org or the signature fails. It does not move the pin: a new stable is `make kernel` and the suites, by whoever moves it. **First run:** 6.12.107 was eleven stables behind 6.12.118 (2026-11-17), and 6.12.107's digest in the signed list was the Makefile's. Moved to 6.12.118 the same day: both arches built, every fragment option taking; `make test` and `make check-qemu`, 393 cases, 0 failed. **Found in moving it:** `modules_install` adds a release's set beside the last, and the engine gives an arm64 machine the first release under `modules-hull-arm64` with a `modules.dep` -- possibly the old one, whose modules the new kernel refuses; each install now removes the other releases' sets of its own `lib/modules`. **And the applies/doesn't-apply note, since the same day: `make kernel-cves`** (`tool/kernel_cves.py`), over the kernel CNA's own records, `vulns.git`, kept as a shallow clone in `$BUILD_DIR/kernel/vulns`. A record applies where its semver ranges leave the pin affected -- its fix not in this stable, or never backported to the series -- and one of its `programFiles`, a `.c` file, has an object beside it in a tree `make kernel` built, so is compiled into this config; one naming only headers is counted apart, for reading by hand. **Measured 2026-11-21**, 18,740 records: on 6.12.118, 68 apply (both arches), 162 affect it in files this config does not build, 6 name headers only; the same records against 6.12.107 give 533 that apply, so the move fixed 465 in what hull's kernel compiles, and against 6.12.1, 1,345. Of the 68 left, unfixed in 6.12 as of the records, some are in what a hull vm uses -- erofs, 9p and netfs, vsock's virtio transport, ext4 -- each the guest's own exposure, KVM and not the guest kernel being the boundary (above). Their fixes reaching 6.12 is what `kernel-check` then reports.

**hull's own kernel has its own modules, since 2026-11-08** (`kernel/common.config`'s last group): `make kernel` builds them with it and installs them, stripped and indexed by depmod, into `modules-hull/lib/modules/RELEASE` beside `vmlinuz-hull`, and the engine shares that tree read-only where the guest's `modprobe` looks, as it shares the host's for the host's kernel. Its initramfs still loads none, every driver a vm boots with being built in.
- **Why it had none:** not the loader's cost -- a module loads only into the build it came from (its vermagic and symbols are that build's), so the host's never could serve this kernel, and none had been built for it. The holder asked why, on 2026-11-08, the loader itself costing little.
- **The plan's `CONFIG_MODULES=n` is left:** "a whole attack class gone" holds where the kernel is the boundary, as a container's is; in a vm it is KVM, and a module root loads in a guest can harm only that guest, which root there could already break.
- **The set** is what tests of network software load: nftables with NAT, masquerade, conntrack and the xtables compat, iptables, bridge, VLAN, bonding, dummy, ifb, macvlan, ipvlan, veth, tun, vxlan, geneve, wireguard, GRE, IPIP, SIT, VRF with policy routing, the qdiscs and classifiers `tc` uses, PPP with PPPoE and L2TP, cfg80211, mac80211 and `mac80211_hwsim`, Bluetooth's `hci_vhci`. Every module netcfgd's rigs name (`mac80211_hwsim`, `cfg80211`, `mac80211`, `dummy`, `nf_tables`, `nfnetlink`, `nft_nat`, `nft_masq`, `nft_chain_nat`, `ppp_generic`, `pppoe`, `hci_vhci`) is in it, read from its `modules.dep`. A module outside it is a line in the fragment. `CONFIG_MODULE_UNLOAD` too, the rigs unloading what they loaded.
- **What a rig meets beyond loading, since 2026-12-08** (netcfgd's inbox 20261208T1123Z): 802.11s, `CONFIG_MAC80211_MESH`, so a hwsim radio makes a mesh point (`iw ... type mp` had been EOPNOTSUPP); `CONFIG_BRIDGE_VLAN_FILTERING`, as distribution kernels have it; and the regulatory database loaded unsigned (`CFG80211_REQUIRE_SIGNED_REGDB` off, which Kconfig allows only beside `CFG80211_CERTIFICATION_ONUS`). Debian signs its `regulatory.db` with its own key, which upstream's compiled-in certificates lack, so a Debian guest's database was refused at boot, `iw reg set` left country 00 and a 5 GHz access point never started. **Rejected:** compiling Debian's certificate in, as Debian's kernel does -- a key file to vendor and keep, for one distribution's database, where a test kernel has no regulatory authority to answer to.
- **Cost, measured:** 116 modules in 4.8 MB; the bzImage 2.66 MB from 2.49, its text 211 KB more (8.95 MB), with the infrastructure the modules hang on (netfilter, the wireless and qdisc cores) built in; built in about four minutes here, as before. A run to its end through hull, on a microvm, ten each alternating at a load of 22: 450 ms against the old kernel's 439, their ranges (413-505, 403-472) overlapping wholly -- nothing a run can tell apart.
- **A microvm gives the share a slot,** so it holds fifteen volumes and segments where it held sixteen.
- **Measured** in `test/qemu_test.sh`: a machine on hull's kernel loading `mac80211_hwsim` and the four its `modules.dep` names, from its own tree, two radios then in `/sys/class/ieee80211`; fifteen volumes a microvm and sixteen q35. **Sabotage:** the share not given, every load failing `No such file or directory`. `hull doctor` says where a build has no modules beside the kernel.

**arm64's, since 2026-11-08: `vmlinuz-hull-arm64`,** for an arm64 machine under emu, where `(kernel hull)` had handed `qemu-system-aarch64` the x86 kernel and the run ended, after the agent's whole wait, *the guest agent never answered*. `make kernel` builds it where the cross compiler is (`ARM64_CC`, as for the arm64 agent), from a source tree of its own, `kernel-arm64/`, an in-tree build being one architecture's: the common fragment and `kernel/arm64.config` -- virt's PCIe host bridge and its PL011 -- the GIC, the timer and PSCI, by which the agent's power-off ends the machine, coming with the architecture. A gzipped Image, which qemu unpacks; 2.8 MB, with 113 modules of the same set in `modules-hull-arm64`. An Image carries no release a reader finds as in a bzImage, so its modules are the one release depmod indexed there. Where it is not built, `(kernel hull)` on arm64 is refused at start naming `make kernel` and the cross compiler.
- **Measured:** an arm64 machine to its end under TCG through hull, three runs each alternating at a load near 50: about 3.7 s on it against about 18.2 s on Debian's fetched arm64 kernel. In `test/qemu_test.sh`: refused with no kernel beside hull; a run to its exit status with a `/proc/version` not Debian's; `mac80211_hwsim` and its four loaded from its own tree, two radios. **Sabotage,** by hand rather than through the suite: the architecture ignored, as in the build before it, the same machine boots the x86 kernel and ends *the guest agent never answered*, 125.
- **The default for an arm64 machine since 2026-11-09,** where it is built, as on x86; Debian's fetched arm64 kernel elsewhere and under `(profile full)`.

**Reproducible, since 2026-11-09:** the kernel's build stamps the builder, the host, the date and a count of builds in its tree into `/proc/version` and the image, so two builds of one version and config differed. The Makefile's `KERNEL_STAMP` fixes all four (`hull@hull`, `#1`, 2026-08-29) on every kernel and module build, x86 and arm64. **Measured:** `make kernel`'s targets built twice, in two build directories at once, gave the same bytes -- `vmlinuz-hull`, `vmlinuz-hull-arm64`, and all 130 and 127 files of the two module trees. **Control:** a kernel built before the stamps differs from both, its `/proc/version` saying `funk@ml350g6-01`. What is left of the bullet above: the toolchain is the host's gcc, not pinned, so a build matches another on the same compiler; and nothing signs the artifact or ships it with a release.

**The first kernel hull provides, built 2026-11-03: fetched, not built** (`cli/kernel_fetch.c`, the pin in `engine/kernel.h`). Under §9's dependency rule, by the holder's word of 2026-11-02, a kernel is downloaded when needed rather than shipped. The plan above, a tiny reproducible kernel of hull's own, is not replaced; this serves the case that was blocking users now.

- **Why now:** a vm boots the host's own `/boot/vmlinuz-RELEASE`, and Ubuntu keeps it `0600` root's, so a rootless vm could not boot there at all.
- **What:** `hull kernel fetch` downloads Debian's generic amd64 kernel package, pinned by version (`6.12.107-1`) and by the package's sha256, into `$XDG_CACHE_HOME/hull/kernel-VERSION/`:
  - its `data.tar.xz` is read out of the `.deb`'s ar archive by hull itself and decompressed by the system's liblzma;
  - its tar is unpacked by the store's layer reader;
  - its modules are moved from `usr/lib/modules` to `lib/modules` and indexed by the host's `depmod -b`.
  - About 108 MB fetched and 121 MB kept; 10 s here. A second fetch finds it there and fetches nothing.
- **When it is used:** where the user cannot read the host's kernel, the engine boots the fetched one, and its modules come from the cache wherever the host's would: the initramfs, `modules.alias` for a USB device's drivers, and the guest's `/lib/modules` share. Where neither kernel is there, the start is refused, naming the command. The download is the command's, not the engine's, so a `hull run` never reaches the network unasked.
- **The generic kernel, not Debian's cloud kernel:** the cloud kernel has no 9p (`CONFIG_9P_FS` unset in its config, read 2026-11-03), and hull's small shares, modules and the like, are 9p wherever a vm's root goes by virtiofs (§4.11).
- **`(kernel fetched)`, the same day:** the fetched kernel by choice where the host's can be read, the same kernel on every host, which is this appendix's aim. Native, as `path:` and `image` are; refused at start, naming the command, where nothing is fetched. **Measured:** a vm under it on a core with the host's `/boot` readable has the package's module directory, and no emulated line; with the choice ignored, the case failed.
- **A pin outlives the pool, since 2026-11-03:** Debian's pool keeps only the versions a release still has, so a point release would have taken the pinned kernel, and with it `hull kernel fetch`, from every user at once. A package the pool answers anything but 200 for is taken from `snapshot.debian.org` as the archive stood on 2026-11-02 (`HULL_DEBIAN_SNAPSHOT`, `engine/kernel.h`), which keeps every version for good, following its redirect to the file by its sha1, and held to the same sha256. Every pin, the kernel's and the sshd's eight, was checked present there. `hull sshd fetch` shares it (`hull_fetch_deb`). `HULL_DEBIAN_POOL` names another pool for a test. **Measured** in `test/cli_test.sh`: the sshd's eight fetched with the pool named as one that has none, each from the snapshot, said so, and making the tree.
- **Not yet:**
  - the pin moving by itself to a newer version, which would need a signed index read and trusted: the pin is moved by hand, and checked against a newer snapshot when it is;
  - arm64's for a vm of its own: arm64 is fetched and booted under emu since 2026-11-03 (`hull kernel fetch --arch arm64`, §12's Phase 2), an arm64 host being what would make it a vm.
- **Measured** in `test/qemu_test.sh`, with `HULL_BOOT_DIR` standing in for an unreadable `/boot`:
  - with nothing fetched, the start is refused, naming `hull kernel fetch`;
  - the fetch puts the kernel in the suite's cache;
  - a vm boots on it with its module directory the package's, which has no `build` or `source` link where the host's install has both;
  - a second fetch downloads nothing.
- **Sabotage:** the engine reading `/boot` whatever `HULL_BOOT_DIR` said failed the refusal and both module-directory cases.

---

# Appendix H — Live migration across engines

**Scope:** migration here means **host-to-host** — moving a *running* machine from one physical machine to another, same backend on both ends. (Cross-backend conversion appears only as a closing aside in H.5; it is a separate and lesser concern.) Note the emu cross-arch property is a host-to-host statement: the two *hosts* may differ in architecture, because TCG guest state never references the host.

## H.1 The dividing principle

Migratability is determined by **where the machine's state lives**:

- **Self-contained engines** (vm, emu, DOSBox, wasm): the entire machine state — CPU, RAM, device models — lives inside the engine process. The engine can serialize everything it owns; migration is theoretically clean and limited only by engineering.
- **Kernel-entangled engines** (ns, chroot, Wine): the "machine" is a set of live host-kernel objects — task structs, sockets, futexes, fd tables, namespaces. The kernel does not export its internal state by design; CRIU reconstructs it from the outside, which is inherently incomplete and permanently best-effort.

## H.2 Migration classes

Three classes, declared per engine in its capability table and — crucially — **recomputed per machine** at plan time, because spec features can demote a machine's class (H.4):

- **live** — iterative pre-copy/post-copy; brownout of milliseconds, connections survive.
- **warm** — stop-copy: pause, serialize, transfer, resume. Downtime proportional to state size.
- **pinned** — cannot leave its host (or can never migrate at all).

## H.3 Verdict per engine

| Engine | Class | Mechanism | Honest caveats |
|---|---|---|---|
| **vm** | **live** (the flagship) | QEMU/cloud-hypervisor pre-copy + dirty-page tracking; mature, decades of production use | virtiofs is the historical weak point — virtiofsd migration support is recent and partial, and is the main engineering risk for Hull's architecture; vsock control connections break (agent reconnects by design); needs compatible machine type + CPU model on both ends |
| **emu** | **live**, plus a unique trick | same QEMU migration machinery — it is largely accelerator-independent | slower dirty-page convergence (TCG overhead). The trick: TCG guest state is **host-arch-independent** — an emu machine can theoretically live-migrate from an x86 host to an ARM host mid-execution |
| **ns** | **warm**, best-effort | CRIU (+ userfaultfd lazy pages for live-ish post-copy); pasta/passt has grown TCP connection migration (driven by KubeVirt) | the caveat list is long and permanent: io_uring, open devices, GPU, some socket states, kernel version/feature parity between hosts; rootless CRIU is further restricted — checkpoint may need a privileged helper, in tension with Hull's rootless-first stance |
| **chroot** | worse than ns | CRIU with *more* host entanglement (no namespace boundary to cut along) | practically: don't |
| **DOSBox** | **warm that feels live** | save-states (DOSBox-X): total machine state is megabytes, so stop-copy completes in well under a second | vanilla DOSBox lacks save-states (engine choice matters); save-state formats are version-fragile — pin the engine version like a projector version |
| **Wine** | **pinned, effectively never** | — | a Wine app is host processes entangled with the host kernel *and* the display server and GPU state; no serialization boundary exists to cut along |
| **wasm** | **live/warm, cleanest of all** | linear memory + stack snapshot; designed-in host independence | cross-arch migration is trivial by construction — wasm shares emu's host-arch-independence without the speed penalty |

Summary of "who can never": nothing is *categorically* never at the whole-engine level except Wine-style engines whose state has no boundary — but any machine on any engine becomes **pinned** the moment it entangles itself with unserializable host state (H.4).

## H.4 Migratability is computed, not assumed

The matrix machinery (§6) applies directly: migration class is a derived property of `engine ∩ features used`. Examples: **device passthrough pins any machine on any hypervisor** — VFIO state cannot be serialized (this is true in every virtualization stack, not a Hull limitation); host networking pins an ns machine; `(fidelity odirect)` with a local block projection requires storage migration or shared storage. `hull plan --explain` therefore answers, per machine, before it ever runs: *live / warm / pinned, and why* — the same honesty contract as everything else, extended to mobility.

## H.5 What Hull's existing design contributes

- **Ingress identity (§8.1) makes migration invisible.** The machine's name, address, and SSH host key belong to the machine, not the host or backend. Cross-host migration re-points the stub resolver; clients reconnect to the same identity. The mechanism built for backend switching covers host switching unchanged.
- **Dir sources migrate by rsync.** Pre-sync the tree while the machine runs, pause, final delta (small, by rsync's nature), resume on the target — the same stop-copy shape as RAM, at file granularity. The CAS store helps when present: content-addressed pre-seeding means the target likely already has most objects.
- **The agent expects disconnection.** The vsock control plane already defines `on_disconnect` semantics (B.4); migration adds a `MIGRATING` state so the agent holds workload state through the reconnect rather than tearing down.
- **Cross-backend migration** gets a defined meaning: vm↔emu with the same guest arch is theoretically supported by QEMU's accel-independent migration stream, *if* the machine uses a constrained "migratable" CPU profile (no host-specific CPU features) — declared in the spec, checked in the plan. This makes **emu the universal migration destination**: any vm machine on a dying x86 host can theoretically land on whatever hardware exists, at emulation speed, while a replacement is found. ns→vm via CRIU-checkpoint-into-an-identical-guest-kernel is a theoretical curiosity worth an experiment, not a promise.

## H.6 Design consequences (v1 scope)

Migration is **not** in the v1 roadmap phases — but three cheap provisions keep the door open: the capability declaration includes a migration-class field from day one; the agent protocol reserves the `MIGRATING` state; and the constrained migratable CPU profile is defined in the spec schema even before anything consumes it. Retrofitting these later would touch every engine; declaring them now costs a page of schema.

---

# Appendix I — Dual licensing & the Enterprise perimeter

*(Business/legal planning, not legal advice — have a lawyer review the final scheme.)*

## I.1 The perimeter rule

Feature lists drift; rules hold. Two rules define the paywall, permanently:

1. **One host, free.** Anything that runs on a single host — every engine, every workflow — is free. Paid features are those whose *value is coordination*: many hosts, or many people.
2. **Bytes in, bytes out — never the product.** Import, export, materialize, verify, and every projector are free forever. Hull's ethos is that your files are the truth; charging to access your own data would convert the decomposition law into hostage-taking and destroy the project's trust foundation.

These two rules protect the named constituencies by construction, not by curation: **development and testing** live entirely on one host (all engines, dir sources, builds, `hull check`, conformance suite, SSH/ingress, systemd integration — free); **nostalgia and preservation** needs the media projectors, quirk machinery, DOSBox-class engines, and import/export (free under rule 2, and strategically so — the retro/preservation community runs on goodwill and is the project's most vocal evangelist base).

## I.2 Free forever (Community)

All engines and the plugin API (third parties write engines without paying — the ecosystem must grow unmetered); dir/tar/media sources and all projectors; the store, builds, OCI pull/push; ingress identity, SSH, multi-machine segments on one host; the CLI, TUI, and GUI managing your own hosts (small N, single user); **warm migration** (`hull move`: stop → rsync → start — it's just files; gating it is both wrong and unenforceable); import/export including bootable export; the conformance suite.

## I.3 Enterprise (paid subscription)

Picked so each is many-hosts/many-people by nature — the vSphere playbook, minus its mistakes:

1. **Live migration orchestration** (the vMotion analog) — pre-copy zero-downtime moves, H.3's flagship. Devs stop-and-restart; fleets can't.
2. **Fleet control plane** — multi-host inventory, placement/scheduling, HA restart on another host, rolling updates across a fleet (the DRS/HA analog).
3. **Team management** — RBAC, SSO/OIDC/LDAP, audit trails, the GUI's "500 hosts, 40 operators" mode. (Solo remote management of your own machines stays free — the shared encrypted protocol already does remote; gating *basic* remote would hit individuals.)
4. **Policy & compliance at scale** — org-wide signing-policy distribution, attestation reporting, fleet-wide CVE exposure reports computed from manifests.
5. **Fleet storage services** — coordinated CAS mirroring / peer-to-peer seeding, scheduled snapshot & backup orchestration with retention policies.
6. **Certified channel & support** — SLA support, certified builds, extended-life guest-kernel stream with backports (the Red Hat axis: same bits, paid assurance).

## I.4 Mechanics

- **The plugin ABI is the license boundary.** Enterprise features ship as separate plugins against the same stable C plugin API that engines use — with **source published** under the scheme in I.5, not as closed binaries. The open core contains **no license checks, no feature flags, no crippleware** — community builds are complete programs, not demos. This keeps the boundary technically honest and the community build auditable.
- **The perimeter is a public covenant.** Publish rules I.1 as a documented promise: features inside the free perimeter never move behind the paywall. Every open-core scandal of the last decade (Docker Desktop's retroactive licensing, HashiCorp's BSL flip → the OpenTofu fork, Broadcom killing VMware's free tier → the mass homelab exodus) was a *perimeter-moved-after-adoption* event. The covenant is the anti-Broadcom clause, and it is also marketing.
- **Homelab allowance.** Enterprise features free up to ~3 hosts, non-commercial. VMware's homelab users were its evangelist pipeline for twenty years; Broadcom's severing of it is the cautionary tale. The overlap between homelabbers and the retro community makes this doubly cheap goodwill.
- **License choice.** Core: **Apache-2.0** recommended — maximal adoption for the spec, formats, and situ descriptions, which benefit from becoming de-facto standards; patent grant included. Alternatives considered: AGPL + commercial dual-license (Qt's model — stronger sales lever, weaker adoption; plausible given the project's Qt lineage) and MPL-2.0 (file-level middle ground). If cloud-vendor freeriding ever materializes, the answer is competing on the enterprise layer, not relicensing the core — see covenant.
- **CLA required** for core contributions (dual licensing requires copyright aggregation); DCO alone is insufficient. Trademark ("Hull") held by the company — the Docker Inc. lesson: the mark, not the code, is the durable commercial asset.
- **Qt note:** the GUI links Qt under LGPLv3 (dynamic linking; fine for both the open GUI and source-available enterprise plugins) unless a commercial Qt license is preferred for static linking or App Store distribution.

## I.5 The enterprise layer is source-available, not binary-only

Binary-only components are a bane for exactly the users Hull courts: they can't be audited, patched, rebuilt for odd platforms, or trusted to outlive the vendor. The enterprise layer therefore publishes its source under a **noncompete source-available license** — semi-free by design:

- **Model: BUSL-style with an FSL-simplified grant.** Each enterprise release's source is public from day one. The license grants: use, modification, and redistribution for any purpose **except** (a) production use of the fleet features beyond the homelab allowance without a subscription, and (b) offering the code, modified or not, as a competing fleet-management product or managed service. Everything else — reading, auditing, patching your own deployment, rebuilding from source, porting to a weird platform — is expressly permitted.
- **The change date is the anti-stranding clause.** Every enterprise release automatically converts to Apache-2.0 N years after its release (2–4; pick once, publish, never extend). The closed surface is thus *permanently bounded*: today's enterprise code is tomorrow's free code on a fixed schedule, users can always see what they will eventually own, and vendor death strands no one. This is the property that answers the binary-blob objection outright.
- **Enforcement is legal, not technical.** Because the restriction lives in the license text, there is still no DRM, no phone-home, no license-key checks in code — builds stay reproducible and the honest-boundary principle of I.4 survives intact. Subscriptions are enforced the way BUSL vendors and JetBrains-style honor models enforce them: contract and audit for organizations, goodwill for individuals.
- **The honest limit, stated plainly:** a noncompete license protects the enterprise *code*, not the feature *space*. Nothing stops a third party who never reads that code from clean-room-building their own fleet manager on top of the Apache core's plugin API — and fencing the feature space would require BUSL-ing the core itself, which is the HashiCorp move and invites the OpenTofu fork. The moat for the feature space is execution speed, the covenant's goodwill, and the change-date bargain — not law. Accept this openly; it is also what keeps the core's Apache promise credible.
- Candidate texts to draft from: **FSL** (cleanest, shortest), **BUSL 1.1** (most precedented, parameterized), **Elastic License 2.0** (no conversion — rejected here: the change date is the trust mechanism), **PolyForm Shield** (noncompete only, no production gate). Final drafting with counsel. Precedent status (checked Aug 2026): no noncompete source-available grant has been squarely tested in court; the nearest data point, *Neo4j v. PureThink/Suhy*, favors licensors but concerns stripping a bolted-on restriction — a risk a standalone license text avoids entirely.

---

# Appendix J — `hull.conf` schema reference (DRAFT v0.1)

The complete key inventory for §4, as designed, in the syntax of §4.1. The authoritative
machine-readable schema will be a situ description generated from this draft. Canonical
spec-field ids (used by capability tables and `--accept` tokens) are the dotted paths shown
in the left columns.

Single-machine files use `(machine …)`; multi-machine files use `(machines (<name> …) …)`
with the same schema per machine (machines in one file form a segment, Appendix D). A
`(build …)` form may live in the same file or in `hull.build.conf`.

## J.1 `(machine …)` — core keys

| Key | Type | Default | Notes |
|---|---|---|---|
| `source` | string | *required* | `"dir:<path>"` (§3.7, primary) · `"tar:<path>"` · `"pack:<path>"` (§3.13) · `"image:<path>"` foreign attach (§3.13), the pc class's first disk · `"media:cdrom\|disk\|floppy"` the drive of `(media …)` a pc machine boots (§5.0) · bare string = image ref in store/registry (§3.5) |
| `mutable` | `direct` \| `overlay` | `direct` for `dir:`, else `overlay` | `direct` writes to the source tree (bind/passthrough only — block projection rejects without `writeback`, §3.9) |
| `layers` | list of `dir:` sources | none | Read-only layers above the source, each above the last, under `(mutable overlay)` (§3.7). chroot, vm and emu; on docker since 2026-10-31, an image of as many layers, each dir's `engine/tree.c` tar one with the owners `owners` gives, loaded as a docker-save tar and named for its config's digest, which names each layer's, so the daemon checks every layer as it loads and refuses a tree that changed between hull's two readings; docker's union puts each above the last as overlayfs does, and a write is the container's, in no layer. The same trees run again from the same image, and its labels are an import's, so `hull gc` takes it once the source is gone. An image ref is refused it. A layer holding an overlay's whiteout, a device node, is refused, as any import of one is |
| `upper` | path | none | The overlay's upper, a directory of the user's that keeps the machine's writes, made if missing, under `(mutable overlay)` (§3.7). chroot, vm and emu; on docker since 2026-10-31, the import's top layer, its whiteouts, character devices 0/0, written as docker's `.wh.NAME` and an opaque directory, `user.overlay.opaque` y as userxattr marks one, given docker's `.wh..wh..opq`, so an upper chroot wrote reads the same on docker; and as the container ends its changes written back: what the daemon lists, `/containers/ID/changes`, each deletion a whiteout the user may make and each added or changed entry as `docker export` has it, the user's, as an upper on disk is on chroot, never a link followed beneath it. A directory made again over one below is listed by docker as each child deleted, so a whiteout each, which reads the same as overlayfs's opaque one. Docker's own mounts, its init, `.dockerenv`, the files it binds over `/etc`, `/dev`, `/proc` and `/sys`, and each volume's destination are left out, being no write of the workload's; a hard link or a device the machine made is not kept, and said. The workload runs as the user and docker's `/` is root's, so a write at the top of the tree is refused there, where chroot's root takes it. A container a later core takes back writes nothing back, its upper having been the old core's to keep |
| `writeback` | `none` \| `sync-on-stop` | `none` | Only meaningful with block projection + `direct`; documents a crash window (§3.9 rule 2) |
| `projection` | `auto` \| `bind` \| `passthrough` \| `block` | `auto` | Planner chooses per engine unless forced (§3.9) |
| `fidelity` | symbols | empty | Declared semantic needs: `inotify`, `flock`, `odirect`, … — planner must satisfy every entry or reject (§3.9 rule 3) |
| `arch` | symbol | `host` | `amd64`, `arm64`, `riscv64`, … Foreign arch ⇒ emu class, or ns with `(binfmt true)` (§5.3) |
| `command` | strings | manifest `RuntimeDefaults.cmd` | Argv; no shell. `entrypoint` semantics come from the manifest (A.4) |
| `workdir` | string | manifest default or `/` | |
| `stop_signal` | string | `SIGTERM`, or the image's `STOPSIGNAL` | What a stop sends first: `SIGQUIT`, `QUIT`, `RTMIN+3` or a number, anything else refused. Built 2026-11-06, an image's being kept in its runtime and read by nothing until then, so nginx, which drains on QUIT and exits at once on TERM, was stopped the wrong way on every engine. chroot's init and the agent send it, docker's `StopSignal` the daemon does. |
| `stop_grace` | duration | `10s`, a PC's `1m` | How long a stop waits before SIGKILL; a PC's guest gets a minute on its power button, since 2026-12-08 (the holder's word), Windows' own shutdown taking longer than compose's ten seconds, and hull-gui's Settings sets it (Shutdown grace, Default following the class); at most ten minutes, compose's `stop_grace_period`. It is the core's, so `hull stop --timeout N` still wins: a frontend that names none sends `timeout_ms` -1, the wire's atom unchanged. |
| `hosts` | strings | none | Each `NAME:ADDRESS`, a line after what `/etc/hosts` already says, compose's `extra_hosts:`. Built 2026-11-06, with the three below. |
| `dns` | strings | the machine's own | Each a nameserver, in place of the resolver hull would give it. |
| `sysctls` | strings | none | Each `NAME=VALUE`. A vm's guest kernel is its own and takes any; docker's are the daemon's; chroot takes `net.*` alone, in a network namespace of the machine's, the rest being the host kernel's: refused, and `(network host)` with them, rather than written to the host. |
| `ulimits` | strings | none | Each `NAME=SOFT` or `NAME=SOFT:HARD`, docker's `--ulimit`. Set before the command and `hull exec` run; raising past the host's hard limit fails on chroot, whose root is not the host's. |
| `shm_size` | size | the engine's own | `/dev/shm`'s size, compose's `shm_size:`; docker's default is 64 MB, which Postgres meets. |
| `tmpfs` | absolute paths | none | A tmpfs at each, mode 1777 as docker's, its writes memory and gone with the machine: what a `(security (readonly_root true))` service writes to, compose's `read_only:` and `tmpfs:` being a pair. The path is made above an overlay, and is refused where the tree lacks it under `(mutable direct)`, as a volume's: never made in the user's own tree. Built 2026-11-06. Compose's options, `size=`, are noted, no engine sizing it yet. |
| `user` | string | the machine's root, or the image's `USER` | `name`, `uid`, either then `:group` or `:gid`, by the machine's own `/etc/passwd` and `/etc/group`, as docker reads them, and that user's `HOME` where the env gives none. Whom the command and `hull exec` run as: not an `(init …)`, which starts its own, refused beside one, nor sshd or `hull commit`. Built 2026-11-06, the frontend dropping an image's `USER` until then, so an image made to run unprivileged ran as root on every engine. **chroot:** with many uids mapped a switch, by the system calls, a raw clone not being able to use glibc's; with the host's one, the map says it, `U host 1`, one uid being able to be any uid, so the tree's files read as that user's and there is nothing to switch to, supplementary groups being what it cannot have. **docker:** the daemon's `User`, and `(user root)` refused, its root being the host's. **vm, emu, virtualbox:** the agent's. dos and pc reject it. `hull import` carries compose's `user:` here, and a Dockerfile's `USER` to the image and, as a step's `(user …)`, to each `RUN` after it, a stage starting again as root. Measured in `test/cli_test.sh`, as many uids and as one, in `test/build_test.sh`, `test/pull_test.sh`, `test/qemu_test.sh` on both classes and `test/docker_test.sh`; an image of the test's own with `USER 101` and a directory 101 owns ran as 101 and wrote there on chroot, vm and docker alike, by hand. **Sabotage,** each ending as root or not at all: the one-uid map left at 0, the switch left out on chroot and in the agent, an image's `USER` not taken, a step's dropped. A key mid-table shifts `MACHINE_BRIDGE` and the rest, which the plan's own check caught: `machine_keys` grows at its end. No published image has been run under this, that being refused here. |
| `env` | `(NAME "value")` entries | empty | Merged over manifest env |
| `env_file` | string | — | dotenv-format file; gitignored secrets belong in `(secrets …)` instead |
| `ports` | `(port …)` entries | empty | `(port (host N) (guest N) (proto tcp\|udp))`; bound on the machine's stable ingress IP (§8.1) |
| `volumes` | `(volume …)` entries | empty | `(volume (host "<path>") (guest "<path>") (mode rw\|ro) [(fill image)])`; or `(layers …)` with an `(upper …)`, or `(block "<image>")`, in place of `host` (§3.7). `(fill image)`, since 2026-11-13: where the host directory is not there or empty when a machine of a stored tree runs, hull first makes it what the tree holds beneath the guest path, as compose fills a named volume from its image the first time; one with anything in it is used as it is, whoever wrote it. Done by the frontend before the engine starts, so on every engine; a directory source has no image, and is said so |
| `cpus` | integer | engine default | ns: cgroup quota (chroot: a systemd scope) · vm/emu: vCPUs |
| `memory` | string | engine default | `"2G"`; ns: cgroup ceiling · vm/emu: hard allocation (§6) |
| `devices` | record | none | `(usb (device (vendor "0403") (product "6001")))`, `(serial "/dev/…")`, `(parallel …)`, `(node …)`; ns: bound in · vm/emu: on a bus of the guest's, `node` rejected (§4.13) |
| `backend` | symbol | `ns` | Class (`ns`/`vm`/`emu`/`dos`/`pc` → host default engine of class) or engine (`chroot`, `docker`, `qemu`, `dosbox`, `qemu-pc`, `virtualbox`, `vmware`, reserved: `hyperv`, …) (§5.0). **ns's default engine is `chroot`, decided by the holder 2026-10-22**: it had been whichever engine was registered first, docker, so a file naming no backend reached for root first, against §7, and a plain directory was refused, docker running none in place. An image not in the store is refused on chroot with `hull pull` it first, where docker pulled it itself. Set in the frontend, which chooses, and in the core, which then agrees; a sabotage leaving the core's unset survives, the plan naming its engine |
| `ssh` | `true` \| `false` \| `dropbear` | `false` | Provision + supervise minimal sshd with user's authorized_keys, all backends (§8.1.3): `true` the image's own sshd, or the fetched dropbear where it has none; `dropbear` the fetched one whatever the image has (chroot, vm, emu, docker); on the pc class the host's OpenSSH in front of the serial port (§5.0) |
| `restart` | `no` \| `on-failure` \| `always` | `no` | Consumed by the systemd generator (§9), not by a daemon |
| `on_disconnect` | `stop` \| `keep` | `stop` | Machine behavior if the core/CLI dies (B.4); `keep` requires later `hull attach` |
| `network` | `bridge` \| `host` \| `nat` \| `none` | the engine's own, `nat` | `bridge` a veth or a vm's tap on a host bridge, hull's own `hull0` or `(bridge NAME)`'s, with the core run as root or in root mode (§7), and docker its own networks; `host` shares the host's (ns only, §6); `nat` a network of the machine's own with NAT out, as no key gives; `none` is lo alone, which a build step has unless it says `(network true)` (Appendix E). Absent, each engine gives its own NATed network: chroot pasta's, docker its bridge, qemu passt's -- since 2026-10-27 on chroot, which until then gave the host's. `ports` need the machine's own network, so neither `host` nor `none` takes them |
| `bridge` | an interface's name, 1 to 15 characters, no `/`, `:` or space | none | The host bridge `(network bridge)` joins, there already; only beside it. The machine's `eth0` is put on it and its addressing is the workload's. Without it, hull's own `hull0` |
| `init` | absolute path | none: the agent is PID 1 | The image's init, which PID 1 becomes once the machine's root is set up: systemd, OpenRC's, sysvinit's or busybox's, for a workload that needs one under it. The agent goes on beside it, and the machine ends by the image's own `/sbin/poweroff` (§4.11). chroot, vm and emu, and docker since 2026-11-23, emulated: PID 1 of a user namespace hull-agent makes in the user's container, the user its root, as on chroot, never the daemon's root (§4.9); busybox init, OpenRC and sysvinit run there, systemd not, the container's cgroup being root's. Refused on docker from 2026-10-31 until then, and not root mode's (§7): root is offered only for a field every rootless engine refuses |
| `segments` | labels, each bare or `(NAME [(subnet "a.b.c.d/n")] [(subnet6 "PREFIX/n")] [(advertise true)] [(advertise_every "30s")] [(advertise_lifetime "D")] [(gateway true)])`, at least one of the two subnets | none | A NIC on each named segment, after the engine's own: `eth1` on, where `eth0` is passt's on a vm or pasta's on chroot, `eth0` on under `(network none)`; refused with `(network host)` (Appendix D). Named per user, not per file, so a runner that may run twice at once names its own. A bare one is given no address; the workload sets its own. One with a subnet, n from 8 to 29 and the host bits clear, is hull's: each machine on it given a drawn address, its NIC up, and every sibling's name in `/etc/hosts`; with a `subnet6`, n from 48 to 120, an IPv6 address drawn too, named beside the IPv4 one, or alone where it has no `subnet`, hull then at its `::1`; `(advertise true)` with a `subnet6` of /64 has hull answer router solicitations, for SLAAC, and `(advertise_every D)` beside it has it advertise unasked as well, every D; `(gateway true)` makes the segment's `.1` and `::1` the way out of a machine of `(network none)`, its default routes through them and a passt of its own behind them. chroot, vm, emu and, since 2026-11-13, docker and a board's (hw) under `(network none)`; with `(on_disconnect keep)` refused, since a segment is the core's. On docker the user still cannot enter the container's namespace -- measured 2026-10-31, `nsenter -n -t PID` on a container of `--network none` refused with EPERM, and the same under `unshare -r` -- so the NIC is made from inside: hull-agent, run as the container's root by `docker exec`, with `NET_ADMIN` and `/dev/net/tun` in the container's bounding set alone, the workload running as the user and holding no capability (§8). This extends the holder's word of 2026-11-03 for `(ssh true)`'s SETUID and SETGID -- a capability in the bounding set for hull's own process in the container, not the workload's -- to `NET_ADMIN`, confined to the container's own network namespace; confirmed by the holder 2026-11-13 ("NET_ADMIN for docker segments is fine, keep it"), root mode remaining the one way a workload holds a capability |
| `impair` | `(SEGMENT (out …) (in …))` … | none | Each way of the machine's link on a segment it names lost, delayed, reordered, duplicated, corrupted or rate-limited in netem's terms, from the start, as `hull segment NAME impair` sets it at runtime (Appendix D). chroot, vm, emu and docker, the link being the core's switch's |
| `tamper` | `(SEGMENT (out …) (in …))` … | none | Each way's targeted faults: a frame matched by `"OFFSET:HEX"` dropped, rewritten, a bit flipped, or replayed (Appendix D). chroot, vm, emu and docker |
| `export` | path | none | The machine's merged root written as a tar to the path once its workload ends, owners and xattrs kept; what `hull build` commits a step from (§7). chroot, vm and emu; on docker since 2026-10-31, `docker export` of the container once its workload ends, read from the daemon unchunked into the file, which is opened when the machine is made so a path that cannot be written is refused before anything runs: the container's root with what the workload wrote, owners as the container has them, no volume but its empty mount point, docker's tar rather than `engine/tree.c`'s, which `hull commit --tar` reads alike. **Without docker's own files, since 2026-10-31:** the daemon's tar holds `/.dockerenv`, its init `/sbin/docker-init`, and an empty `/etc/hosts`, `/etc/hostname` and `/etc/resolv.conf`, which its init layer lays over the image's for the files it binds there; hull reads the tar as it passes, leaves out the first two and a `/sbin` no tree had, and gives the three `/etc` files from the topmost of the machine's trees that holds them -- the source, its layers, its upper -- or leaves them out where none does. A `hull build` step on docker had committed every one of them, its parent's `/etc/resolv.conf` replaced by docker's empty one. An image ref's source has no tree here, so its three are docker's. A failure empties the file, says why, and makes the end 125, as on chroot. A container a later core takes back exports nothing, its file having been the old core's |
| `owners` | path | none | A manifest of the tree's owners, given back in the machine as it starts; written by hull for a stored tree, from its manifest, rather than by hand (§7, §4.11). chroot, vm and emu; on docker since 2026-10-31, given in the dir's import, `engine/tree.c`'s tar carrying each listed owner in place of the disk's, so the container sees it as that owner while the user's file stays the user's, and the import's digest, its name, covers them; an image ref is refused it, keeping its own. What is not listed is the user's in the container, which the workload, run as the user, can write, where on chroot it is the namespace's root |
| `security` | record | — | `readonly_root`, `no_new_privs`, `verity` and `allow`, J.2 (§7) |
| `secrets` | map | none | Named secrets, each at `/run/hull/secrets/NAME` in a private tmpfs, J.3 (Appendix C) |
| `media` | entries | none | `(medium …)` each: a disc, floppy or disk image the machine is given, J.4 (§3.10, §3.13) |
| `tuning` | record | none | Class- and engine-level tuning, J.5 (§4) |
| `hostname` | string | machine name | Also the ingress DNS label `<name>.hull` (§8.1) |
| `after` | machine names | none | In `(machines …)` only: the machine starts once each named sibling is up -- started, and ready where it says how. A name not in the file, the machine itself, or a ring is refused (§4.8) |
| `ready` | `(ready (command …) (interval "D") (timeout "D"))` or `(ready (port N) …)`, or `(ready (ended true))` | interval `1s`, timeout `5m` | In `(machines …)` only: when the machine is up for those `after` it -- its command, run in it, exiting 0, or its own port N taking a connection, or its own end, with 0, however long that takes: one of them; asked from its start, every interval, and the run stopped at the timeout (§4.8) |
| `pool` | label | none, unlimited | The pool a machine takes a slot of (§4.12), which the user's `~/.config/hull/pools.conf` names with its capacity, `(pools (ci (capacity 4)))`; hull's own, asked of no engine. A run whose pool is full waits, saying so on stderr and again each minute, until a slot frees: `hull run --wait D` gives up after D, `--no-wait` at once, each ending 75. A pool the file does not name is refused |
| `display` | `window` \| `vnc` \| `local` | none | `window`: a window of the machine's on the X display of the run, its `DISPLAY` and `XAUTHORITY` given in the plan as `(screen …)`; DOSBox's, qemu-pc's and a qemu vm's own SDL window, refused by every other engine at plan, and refused where `DISPLAY` is not set. `vnc`: qemu-pc's and a qemu vm's, port 5900 at the machine's address, and hull-gui's here as `local` is where 2D. `local`: shown by this host's hull-gui alone, by qemu's D-Bus display linked as `hull/display/ADDRESS`, with 3D where `(gpu …)` gives it (§5.2); qemu-pc and qemu |
| `arguments` | strings | none | What the image's entrypoint is given in place of its command, as `docker run IMAGE ARGS`; with a tree that has no entrypoint, its command. Refused beside `command`, which is all that runs, and by every engine where the image is not in the store, what its entrypoint is not being known (§9) |
| `ends_run` | boolean | `false` | In `(machines …)` only: the file's run ends when this machine does, or with the last of those that say so, and the rest are stopped (§4.8) |
| `sleep` | boolean | `false` | The guest may suspend itself and resume, its own kernel doing both (§4.11): ACPI S3 on qemu's q35, woken by its RTC's alarm or `hull wake ID`, and hibernation, S4, to a swap disk hull gives it and resumed by a new qemu. Needs `(projection block)` and block volumes alone, Linux's 9p and virtiofs being unable to suspend; the agent then takes a virtio-serial port. Refused by every other engine |

## J.2 `(security …)` (§7)

| Key | Type | Default | Notes |
|---|---|---|---|
| `readonly_root` | boolean | `false` | |
| `no_new_privs` | boolean | `true` | ns class |
| `verity` | boolean | `false` | A stored source's files checked against the fs-verity digests its composefs image pins, as they are read (§3.2); on qemu by the guest's kernel, on chroot by hull's FUSE server, against the manifest's own names; only on a stored root |
| `allow` | symbols | empty | Additive: capability grants (ns) / device passthrough ids (vm). There is deliberately no `privileged` key — the vm class is the escape hatch |

## J.3 `(secrets …)` (Appendix C)

Entries `(<name> (source "…") (expose env))`, `expose` optional. `source`: `"file:<path>"` ·
`"age:<path>"` · `"exec:<argv>"`. Materialized to machine-private tmpfs
`/run/hull/secrets/<name>` (mode 0400) on every backend; excluded from `hull commit` by
construction. `(expose env)` opts one secret into env injection (warned).

## J.4 `(media …)` (§3.10, §3.13)

Entries are `(medium …)`:

| Key | Type | Notes |
|---|---|---|
| `type` | symbol | `cdrom`, `floppy`, `disk`, `usb` on a pc; `nor` on a vm, a NOR flash (§3.15); … — engine must list it in `media_types` |
| `source` | string | `dir:` collection (files + `media.conf` + `quirks/`), `tar:`, `pack:`, or foreign `image:` |
| `size` | string | A disk collection served that large, zeros after its files, for the guest to grow its partition into; refused smaller than the collection and on an `image:`; on the pc class alone (`media.size`), since 2026-11-20 (§3.13) |

## J.5 `(tuning …)` — class- and engine-level tuning (§4)

Entries may be named for a **class** (applies to any engine of that class) or a **concrete
engine** (overrides the class entry). Non-applicable entries warn.

| Entry.Key | Type | Default | Notes |
|---|---|---|---|
| `vm.profile` | `micro` \| `full` | `micro` | micro: qemu & native engines, on qemu a microvm on hull's own kernel and q35 on any other (§4.11), `full` pinning q35; virtualbox declares it emulated, a full PC being all it has, so that a file naming no profile flips (§12); vmware/hyperv are full-only (§5.2) |
| `vm.kernel` | `bundled` \| `image` \| `"path:<file>"` | `bundled` | Appendix F |
| `vm.cpu_profile` | `host` \| `migratable` | `host` | `migratable` = constrained model, enables vm↔emu/live migration (H.5/H.6) |
| `qemu.accel` | `auto` \| `kvm` \| `tcg` | `auto` | `auto` alone, the class choosing: KVM for vm, TCG for emu. `tcg` and `kvm` are refused, saying the backend that gives each -- `(backend emu)` is how a machine is emulated (§4.5) |
| `qemu.transport` | `auto` \| `vsock` \| `serial` \| `uart` | `auto` | The agent's channel: vsock, a virtio-serial port behind a unix socket in the machine's directory, or a 16550 UART behind one, for a kernel with no virtio-serial (no `on_disconnect keep`); `auto` takes vsock where `/dev/vhost-vsock` is open to the user (§4) |
| `qemu.share` | `auto` \| `9p` \| `virtiofs` | `auto` | How a tree reaches the guest. `auto` is virtiofs where virtiofsd is installed and the kernel is known to have it, else 9p, and follows the default if it moves; `9p` and `virtiofs` pin one (§4.11) |
| `qemu.iommu` | boolean | `false` | An `intel-iommu` in the guest, booted `intel_iommu=on`, so its root may give a device to `vfio-pci` (§4.13); q35 alone |
| `qemu.gpu` | `2d` \| `virgl` \| `venus` | `2d` | A screen's 3D on the host's GPU: virgl forwards OpenGL, Venus Vulkan (which needs `/dev/udmabuf` the user's and `virgl_render_server`, Debian's `virgl-server`); needs `(display …)` (§5.2) |
| `qemu.sound` | `none` \| `virtio` | `none` | A virtio sound card, heard on this host where the screen is shown here, silent by VNC; needs `(display …)` (§5.2) |
| `emu.cores_scale` | number | `1` | vCPU over-provision to offset TCG cost (§5.3) |
| `emu.boot_limit` | count | `300` | Seconds a guest under emu may take to boot to its agent; a vm under KVM has 60 (§4.11, J.5's notes) |
| `ns.binfmt` | boolean | `false` | qemu-user for foreign-arch sources; matrix: emulated (§5.3) |
| `virtualbox.gui` | boolean | `false` | |
| `mobile.gpu` | `auto` \| `host` \| `software` | `auto` | A phone's GPU (§5.4): `host` the host's, by the emulator's OpenGL ES and Vulkan translators; `software` SwiftShader on the CPU; `auto` the host's where the run has an X display and a render node is open to the user, else software. The emulator's host GPU renders through an X display: with none it fails ("Could not start renderer", "Failed to get EGL display"), so `host` where DISPLAY is not set is refused. **A phone in hull-gui, since 2026-12-08** (the holder's word): with no `(display window)` the run's DISPLAY is still handed to the emulator, which renders on the GPU through it with `-no-window` and draws nothing on it, the frame reaching hull-gui by `-share-vid` as before -- measured on the holder's display, an RTX 3060 by OpenGL ES 3.1, booted in 57-60 s against SwiftShader's 71-95, no window on the screen. Before, every phone shown in hull-gui ran on SwiftShader. Where XAUTHORITY is not set the run hands over `~/.Xauthority`, as Xlib reads it, since 2026-12-10: the emulator's HOME is its own, and on a display that asks for the cookie the phone never booted, saying nothing. A display with no GPU behind it (Xvfb, `ssh -X`) renders by Mesa's llvmpipe on the CPU, about as SwiftShader does: booted in 142 and 120 s against 119 and 93, 57 and 84 frames of a Settings scroll against 69 and 81, alternating at a load of 40, so not told apart; `(gpu software)` asks for SwiftShader. Measured 2026-12-01 on an X display: Android saw an RTX 3060 by OpenGL ES 3.1 and booted in 33 s against software's 49 |
| `mobile.accel` | `auto` \| `kvm` \| `tcg` | `auto` | A phone's CPU (§5.4): `auto` KVM where `/dev/kvm` is open to the user, a Cuttlefish phone told it has MOVBE where KVM emulates it, else TCG; `tcg` on Cuttlefish for qemu's own CPU, `max` less AVX as emu's (§5.3), MOVBE kept, at about a tenth of the speed; the emulator takes KVM only |
| `mobile.state` | path | none, a run's own | The device's own directory under `(mutable direct)`, its data kept there between runs; refused without direct, and direct refused without it. The engine syncs the phone before it ends it, the emulator's end being a kill |
| `mobile.fold` | `(width W) (height H)` | none | A folding phone's outer screen (§5.4), `(width …)` and `(height …)` then its inner one's and required: either may be the taller, the emulator's one display being as large as both need and each a part of it. `hull exec ID -- emu fold`, `emu unfold` and `emu posture 1|2|3` move the hinge; hull sets the display's size with it. android-emulator's alone |
| `mobile.speaker` | path | none | A WAV file made of what the phone plays, 44.1 kHz stereo. android-emulator's alone |
| `mobile.microphone` | `silence` \| `tone` | `silence` | What an app that records hears: nothing, or a steady tone between 200 and 300 Hz without end (§5.4). android-emulator's alone |
| `pc.machine` | `pc` \| `q35` \| `isapc` \| a board | `pc` | The PC qemu builds: an i440FX, a Q35, or an ISA-only machine; or a microcontroller board booted from its firmware, `arduino-uno`, `stm32vldiscovery`, `at89c51ed2`, the ESP32s from `esp32` to `heltec-wifi-lora-32`, and the rest (§5.0) |
| `pc.vga` | `std` \| `cirrus` \| `vmware` \| `virtio` \| `vbox` \| `none` | `std` | Its display card; `virtio`, virtio-vga, is the one whose mode a guest driver sets to a viewer's window, as Windows' does from `hull setup windows --drivers` (§5.0); `vbox`, VirtualBox's own SVGA card, virtualbox-pc's alone, whose default there is `vmware`, VMSVGA |
| `pc.gpu` | `2d` \| `virgl` \| `venus` | `2d` | A screen's 3D on the host's GPU, as `qemu.gpu`: the card is virtio-vga-gl, VGA for the firmware and the boot, beside no other `vga` but `virtio`; the guest needs Mesa's driver, which Windows has none of (§5.2) |
| `pc.pointer` | `ps2` \| `tablet` | `ps2` | The pointer: a PS/2 mouse, moved by deltas, which hull-gui's screen captures (Right Ctrl releasing), or a USB tablet on a UHCI of its own, its pointer where the viewer's is and nothing captured; every Windows from 98 and every Linux drives it with no driver added |
| `pc.nic` | `ne2k_pci` \| `ne2k_isa` \| `pcnet` \| `rtl8139` \| `e1000` \| `e1000e` \| `virtio` | `ne2k_pci` | Its network card, with `(network nat)` |
| `pc.sound` | `none` \| `sb16` \| `adlib` \| `gus` \| `es1370` \| `ac97` \| `hda` | `none` | Its sound card, heard with `(display window)` |
| `pc.firmware` | `bios` \| `uefi` \| `uefi-secure` | `bios` | SeaBIOS, or OVMF with no variable store, so a system boots by its default loader path. `uefi-secure` is Secure Boot, OVMF's secure-boot build under SMM, q35 alone, its variables a copy of Debian's store enrolled with Microsoft's keys, kept in `pc.state` |
| `pc.accel` | `auto` \| `kvm` \| `tcg` | `auto` | KVM where `/dev/kvm` is open, else emulated; `tcg` for a system that wants the emulated CPU's timing |
| `pc.cpu` | `host` \| `max` \| `qemu64` \| `486` \| `pentium` \| `pentium3` \| `core2duo` \| `skylake` | none, qemu's own `qemu64` | The CPU the system sees: `host` the host's under KVM, under TCG qemu's `max` less AVX as an emu guest's (§5.3; `max` itself for a system that needs AVX2), and `skylake` under TCG the model less the same AVX family, as Windows 11 wants SSE4.2 and POPCNT that `qemu64` lacks; an old model for an old system |
| `pc.tpm` | boolean | `false` | A TPM 2.0 in software, swtpm's, its state in `pc.state`: CRB on q35, TIS on `pc` |
| `pc.state` | path | none, a run's own | A directory for the machine's firmware variables and its TPM's state, its identity as its disk is: written in place under `(mutable direct)`, copied for the run under an overlay and thrown away with it |
| `pc.boot_key` | seconds, 1 to 3600 | none | Enter pressed on the keyboard by qemu's monitor once a second for that long from the start: the key a UEFI disc's *Press any key to boot from CD* waits for, Windows' among them, with nobody at a headless screen to give it. Off unless asked, since a key that late answers whatever the installer asks next |
| `docker.*` / `vmware.*` / `hyperv.*` | — | — | Reserved; defined with each adapter |

## J.6 `(build …)` and its steps (§3.6, Appendix E)

`(build (base …) (steps (step …) …))`; the `step.` keys below are each step's entries.

| Key | Type | Default | Notes |
|---|---|---|---|
| `build.base` | string | *required* | Image ref, `dir:`, `scratch` (nothing) or `stage:NAME` |
| `build.stages` | `(stage (name …) (base …) (steps …) (runtime …))` entries | empty | Builds before the build, in order, as a Dockerfile's earlier stages are; each may name an earlier one in `stage:NAME` or a copy's `stage` |
| `build.runtime` | A.4's keys | the base's | `(cmd …)`, `(entrypoint …)`, `(env (NAME "value") …)`, `(ports "80/tcp" …)`, `(stop_signal …)`, `(user …)`, `(volumes "/data" …)`, `(workdir …)`: the image's, laid over the base's when the last step is done, env merged by name, ports and volumes joined, the rest replaced; an empty `(cmd)` clears the base's, as an ENTRYPOINT does a CMD |
| `step.name` | string | *required* | |
| `step.run` | string | — | Shell line, run in the step sandbox |
| `step.copy` | `(path (from …) (to …) (stage …) (unpack true) (exclude …))` entries | empty | Declared inputs, content-hashed before mount; with `stage`, `from` is a path in that stage's tree; `unpack`, a tar's contents at a new or empty `to`; `exclude`, `.dockerignore`'s patterns left out of a tree (§9). A file copied to a path ending `/` goes into it |
| `step.inputs` | strings | empty | Extra cache-key inputs (paths, content-hashed) |
| `step.network` | boolean | `false` | `true` demotes cache to time-bucketed (`refresh`) |
| `step.refresh` | duration string | `"7d"` | Only with `(network true)` |
| `step.backend` | symbol | `ns` | Per-step engine (module-building steps: vm) |
| `step.discard` | strings | empty | Paths dropped at commit |
| `step.env` | `(NAME "value")` entries | empty | Over the parent's runtime env, for this step's run alone |
| `step.workdir` | string | the parent's runtime workdir, or `/` | Absolute; made in the tree where missing, as docker makes a WORKDIR |

## J.7 Multi-machine files (Appendix D)

`(machines (<name> …) …)`; machines share a segment by naming it, and are named to each other
where it has a subnet, by `/etc/hosts` and by hull answering DNS at its `.1` (Appendix D); only
`ports`-declared endpoints reachable from the host. They start together but for `after`, which
waits on a sibling being up, `ready` saying when that is (J.1, §4.8). Mixed
`backend` per machine is supported and is the point. Compose and Vagrant dialects (§9)
compile onto exactly this schema; dialects never add keys this schema lacks.

## J.8 Validation model

Every key above has a canonical field id; engines publish support per id
(native/emulated/rejected — §6). Unknown keys are **errors**, not warnings. Unknown
*values* of known keys are rejections with the engine's declared reason. `hull plan
--explain` prints the resolution of every key for the selected backend; `hull check
--backend a,b,c` is the CI gate.

---
