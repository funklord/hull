# Hull -- journal

What was true once, moved out of `project.md` whole and byte for byte,
oldest first: appended to, never rewritten (working-practice.md, *split
by lifetime*).

## 2026-12-01: moved from project.md

project.md passed 1 MiB, the most `test/spec_test` reads, so two
sections that describe a moment rather than the design moved here:
the planning session's handoff notes, and Appendix G, a survey dated
August 2026.

# Appendix G — Competitive landscape & build-vs-adopt (surveyed August 2026)

A snapshot of the projects nearest to Hull's territory, and what each one means for the plan.

## G.1 Incus — the closest competitor

Incus is actively developed and healthy: monthly feature releases, **7.3 shipped July 2026**, **7.0.1 LTS supported to June 2031**, containers and VMs as first-class instance types with increasingly shared capabilities (SELinux confinement, nested virt, GPU sharing via virtio-gpu native-context), and it has grown **OCI application-container support** with static network config. Its `incus port-forward` and unified instance CLI overlap directly with Hull's pitch.

Where Hull still differentiates: Incus is a **system-daemon architecture** (incusd, typically root, group membership ≈ admin) rather than Hull's no-root-daemon, rootless-first model; its native image format is its own tarball/volume formats with OCI grafted on for app containers, not a plain-file CAS; its container/VM duality is *managed convergence* of two instance types rather than a single spec compiled through a tested capability matrix — behavior differences between the two are documented prose, not machine-checked contracts; and it has no microVM tier (its VMs are full QEMU boots). Verdict: Incus is the project to beat on breadth, and the strongest argument for keeping Hull's scope narrow — dev-machine UX, not cluster management. Anyone needing clustering/HA today should just use Incus, and the plan should say so.

## G.2 libkrun / crun-krun — validation of the vm backend

Podman can already run a container in a microVM by swapping the OCI runtime to `krun` (libkrun) — same image, same invocation, a kernel of its own — which is precisely Hull's `(backend vm)` concept expressed at the OCI-runtime layer. Red Hat is pushing it for AI-workload isolation (RamaLama). Current state: early-stage, Linux-only, GPU enablement still in progress, and the choice of a VM is a runtime *flag* rather than a first-class, capability-checked spec field — `podman exec` support in krun was, notably, a tracked issue rather than a given, which is exactly the class of drift Hull's conformance suite exists to prevent. Verdict: **adopt, don't fork** — evaluate libkrun as the vm driver's hypervisor library (it would replace bespoke QEMU-microvm orchestration and possibly the bundled-kernel burden, since libkrun ships its own), with cloud-hypervisor as fallback. This could materially shrink Phase 4's native-microVM work and de-risk §11.1.

## G.3 composefs / podman store — the tide is with us

The ecosystem is converging on Hull's storage direction: podman has an open proposal to make **composefs a firm dependency**, and bootc is building a **composefs-native backend** for bootable containers; Red Hat has moved podman/bootc/composefs toward CNCF stewardship. Verdict: strong validation of §3, plus a warning — if podman's store becomes composefs-native CAS too, Hull's store is less of a differentiator on its own. The durable differentiators remain the manifest-as-image model (no layers at rest), ownership classes, and the spec/matrix layer above the store.

## G.4 systemd-vmspawn / nspawn — watch, integrate, don't compete

vmspawn (boot the same directory tree/image as a VM that nspawn boots as a container) keeps maturing but is still catching up to nspawn feature-wise — e.g. ephemeral modes were still an open feature request in 2026. It's plumbing, not product: no image distribution, no build story, no capability contract. Verdict: no threat to the plan; the systemd generator (§9) should target compatibility with `machinectl` conventions so Hull machines appear alongside nspawn/vmspawn ones.

## G.5 Revised build-vs-adopt table

| Component | Decision (updated) |
|---|---|
| Low-level container runtime | build: the chroot engine (§4.8); crun dropped 2026-11-30 (§11.10) |
| microVM hypervisor | **evaluate libkrun first**, then cloud-hypervisor, then QEMU-microvm; bundled-kernel pipeline (App. F) only if libkrun's kernel path is insufficient |
| Rootless networking | adopt: pasta |
| Image mounting | adopt: composefs/EROFS (ecosystem-aligned) |
| CAS + manifest model | **build** (core differentiator) |
| Spec + capability matrix + conformance suite | **build** (the product) |
| Guest agent + vsock protocol | build (small; no reusable equivalent with these exact semantics) |
| Clustering / HA / multi-host | **don't build** — defer to Incus, say so in docs |

## G.6 Positioning vs. podman — on paper

Podman is the strongest sibling, so the differentiation must be stated precisely. Where the ground is shared: rootless, no root daemon, OCI interop, systemd generation (quadlets), even microVMs via krun. Any pitch that ignores this loses.

Where Hull is a different *kind* of thing:

1. **Files-first vs. image-first.** Podman is Docker-shaped: the image/registry pipeline is the primary object and `--rootfs` is an edge case. Hull inverts this: the directory is the primary object, the store optional (§3.7–3.8). Podman cannot delete the registry from a CI pipeline; Hull's main workflow never had one.
2. **Machines vs. containers.** Podman runs Linux containers; `podman machine` exists to *host* containers, and krun is a runtime flag. Hull's unit is *the machine*, with containers as one engine class among several — VMware, VirtualBox, Hyper-V, QEMU-full, TCG cross-arch machines, and the retro/media tier are not on podman's map at all, nor is running *your workload itself* as a VM with identical UX.
3. **The contract vs. the flag.** Podman's behavior varies quietly across rootless/rootful, driver, and runtime; discovering the differences is the user's job. Hull's capability matrix + conformance suite make behavioral equivalence a *tested product feature* with plan-time refusals (§6). This is the deepest difference: Hull sells a guarantee, podman sells a toolset.
4. **Identity.** No podman equivalent of ingress identity (§8.1): stable per-machine address, DNS name, and SSH host key that survive backend *and host* switches.
5. **The decomposition law.** Nothing in podman's universe corresponds to §3.11/§3.13: foreign VM images, media, canonical packs, quirk patches, provable lossless import. `podman save` emits a non-canonical tarball; `hull pack` emits a content-addressed identity.
6. **Described formats.** Hull's formats and protocols are situ-described artifacts with generated accessors (§3.12); podman's are implementation-defined Go structs.

Where podman is honestly better today: maturity, Docker-CLI drop-in compatibility, Kubernetes YAML support (`play kube`), Red Hat backing, and a decade of production hardening. The strategic conclusion follows: **don't fight podman for "Docker replacement" — podman won that.** Hull competes one layer up, where podman doesn't play; podman is a *candidate adapter engine* inside Hull (§5.0 notes the variant), not the rival. The rivalry, if it ever comes, arrives when podman grows a spec layer — and Hull's defense is the conformance contract and the decomposition law, neither of which bolts onto an image-first architecture after the fact.

---

*Appendix G sources: Incus news (linuxcontainers.org), Incus 7.2 coverage (linuxiac.com), Red Hat Developer on libkrun/RamaLama, containers/podman#24829 (composefs), bootc-dev/bootc#1190 (composefs-native backend), crun#2090 (krun exec), systemd#39050 (vmspawn ephemeral), systemd-vmspawn(1).*

---


## Handoff notes (for the implementation session)

This document was drafted in planning-only mode on mobile. When this project moves into Claude Code with repo access, the pending work, in order:

1. **Read the situ repo.** Judge actual capabilities and syntax; then rewrite Appendix A (manifest canonical encoding) and Appendix B (agent protocol) as situ descriptions if expressible — checking specifically whether deterministic canonical encoding (sorted keys, definite lengths) is expressible in situ as-is or needs an extension. Validate §3.12's assumptions. The `.hull` pack format and the in-fs collection format (§3.13) are the other two situ-first specs.
2. **Ingest the project guidelines** (not yet received here): Qt/Widgets GUI, TUI, C core server, shared encrypted protocol. §2 and §7 already sketch the frontend/core split (per-user, unprivileged, socket-activated core; CLI/TUI/GUI as peer frontends); finalize it against the real guidelines and reconcile the shared protocol with Appendix B — likely: shared protocol frontend↔core, minimal vsock protocol core↔guest-agent.
3. **Review the two Phase 1 artifact drafts** `hull_engine.h` and Appendix J: the C plugin ABI header (engine interface + capability declaration, §5.0) and the complete hull.conf schema reference (§4, folded in as Appendix J). Both are marked DRAFT — regenerate their encodings/ids from situ once step 1 lands.
4. Then the Phase 1 build order (§12) applies as written: core + docker & qemu engines first.
