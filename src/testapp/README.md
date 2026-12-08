# testapp/ — self-authored GDK bring-up fixture

The project's first binary and permanent bring-up fixture: a **minimal GameCore
app we write ourselves** against the public GDK. Not a game — a known, fully
understood, leak-free executable that exercises the layer end to end.

## Why it exists
The loader + shims need something to run against *before* any real game. Authoring
our own fixture makes that a strength, not the untested-stand-in weakness the
scene's abandoned attempts had (see `../../research/04-architecture-and-roadmap.md`
§"Bring-up path"). It's also a reproducible, legal unit test for every feature.

## What it does (planned, grow incrementally)
1. Call a handful of **GDK/GameCore OS APIs** (runtime init, user/identity stub,
   storage mount) — exercises the platform shims.
2. Create a **D3D12 device + swapchain and draw a triangle** — exercises the
   loader, graphics translation, and present path.
3. Grow into harder features one at a time: compute, descriptor heaps, mesh
   shaders, a BCPack-compressed texture, DirectStorage streaming — each a
   reproducible test for the matching component.

All runs emit through `observability/` so the first end-to-end launch already
produces a trace, validation output, and a crash dump if it faults.

## Status
TODO — needs the GDK installed (`winget install Microsoft.GDK`) and a toolchain.
No code yet.
