# Clean-Room Xbox Series X|S Compatibility Layer — Workspace

A personal, technical-exercise project to build a **clean-room, general-purpose
compatibility/translation layer** for running Xbox Series X|S game binaries on
Windows PC — the user supplying their own legally-obtained game files.

This is **not** a port of any specific leaked title. It is content-neutral
tooling, in the same category as VKD3D-Proton, DXVK, RPCS3, and N64: Recompiled.

## What "it" actually is (and isn't)

Because the Xbox Series CPU is **x86-64** (AMD Zen 2), this is **not** a classic
CPU emulator. The game's machine code runs natively on a PC CPU. The entire
problem is a **userspace platform + graphics translation layer** — much closer
to Wine/Proton than to Dolphin or RPCS3. "Emulator" is the colloquial word;
"compatibility layer" / "static-recompilation + shim stack" is the accurate one.

## Scope line (the rule this project is built on)

- ✅ **Build the tool.** Loader, OS/platform shims, graphics translation, shader
  translation, texture/asset decode, memory model, input/audio. All general.
- ❌ **Do not build it *out of* or *for* stolen material.** No dependency on any
  leaked pre-release game build or leaked assets.
- ❌ **DRM/encryption circumvention is out of scope.** The project consumes
  *already-decrypted* inputs that the user is responsible for providing from
  hardware/software they own. We do not design, implement, or document defeat
  of any encryption or copy-protection scheme (DMCA §1201 line). Get an IP
  lawyer's read before doing anything in that area.

See [`TAINT-POLICY.md`](TAINT-POLICY.md) for the exact allowed/forbidden list
and [`SOURCES.md`](SOURCES.md) for the provenance log every fact here traces to.

## Files

| File | Purpose |
|---|---|
| [`TAINT-POLICY.md`](TAINT-POLICY.md) | Clean-room rules: what we may/may not look at |
| [`SOURCES.md`](SOURCES.md) | Provenance log — every public source, dated |
| [`TARGET-SPEC.md`](TARGET-SPEC.md) | The one host spec this build targets (detected) |
| [`research/01-hardware.md`](research/01-hardware.md) | Series X|S hardware (public specs) |
| [`research/02-graphics-and-shaders.md`](research/02-graphics-and-shaders.md) | D3D12.X→D3D12/Vulkan + RDNA2 shader translation |
| [`research/03-platform-and-prior-art.md`](research/03-platform-and-prior-art.md) | GDK/GameCore surface + existing projects |
| [`research/04-architecture-and-roadmap.md`](research/04-architecture-and-roadmap.md) | Proposed architecture + a clean bring-up path |
| [`research/05-observability.md`](research/05-observability.md) | Logging, metrics, validation & crash handling (build first) |
| [`research/06-reference-implementations.md`](research/06-reference-implementations.md) | Lessons from XSEmu / vkd3d-proton / dxil-spirv (+ corrections) |
| [`src/`](src/) | Code scaffold — observability module stubbed (build-first) |

## Status

Code scaffolding started — the **observability** subsystem (component #0) is
stubbed under [`src/`](src/); **not yet compiled** (no toolchain/GDK installed).
This build targets **one specific host**
(see [`TARGET-SPEC.md`](TARGET-SPEC.md)), not arbitrary PCs. Next concrete step is the clean bring-up
harness described in `04-architecture-and-roadmap.md` (§"Bring-up path") — a
**self-authored GDK test app** as the first binary the loader targets, so the
whole stack is validated against something we own and understand before any
real game is involved.

_Last updated: 2026-12-06_
