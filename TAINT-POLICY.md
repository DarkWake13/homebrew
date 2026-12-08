# Clean-Room Taint Policy

The legal value of this project depends on its implementation being **derived
only from independent reverse engineering and licensed/public material** — never
from leaked or stolen source (cf. *Sega v. Accolade*, *Sony v. Connectix*: these
protect independent reimplementation for interoperability, **not** copying).

Keeping this discipline is also just good engineering: if every fact traces to a
documented public source, the project is auditable and defensible.

## FORBIDDEN inputs (never read, reference, or derive from)

- Any **leaked Xbox GDK internal source** or leaked Microsoft system/OS source.
- Any **leaked Xbox system software / firmware / boot code**.
- Any **leaked pre-release game build or assets** (incl. the GTA VI leak that
  catalyzed the current scene). This project must not depend on any specific
  stolen title to build, test, or function.
- **Decompilation of Microsoft system binaries** or extraction of their code.
- **Encryption keys, DRM internals, or circumvention code** of any kind.

If a tempting source is of unknown provenance, treat it as forbidden until
proven public/licensed.

## ALLOWED inputs (log each one in SOURCES.md)

- **Public Microsoft GDK** (binary release + public headers): `winget install
  Microsoft.GDK`, `github.com/microsoft/GDK`, `github.com/microsoft/Xbox-GDK-Samples`.
- **Public Microsoft Learn docs** (`learn.microsoft.com/gaming`) — fully public
  as of 2026.
- **Public AMD RDNA 2 ISA / architecture documentation.**
- **Open-source translation projects** — vkd3d-proton, dxil-spirv, DXVK, SDL,
  N64Recomp, etc. (see license note below).
- **Public hardware specifications and reputable technical journalism.**
- **Our own test applications** authored against the public GDK.

## License vs. taint (two different things)

Using LGPL/MIT open-source code (vkd3d-proton and dxil-spirv are **LGPLv2**) is a
**license-compliance** matter, not a taint matter — it's licensed, you're allowed
to use it, just follow the license (dynamic linking / source availability for
LGPL). Keep any such code clearly segregated and attributed. This is categorically
different from leaked proprietary source, which is forbidden regardless.

**XSEmu is a special case: GPL-3.0 and NOT clean-room.** It "started from XCL" and
bundles VIctory and CGBJ (GPL) code. Read its **public architecture descriptions**
(the xsemu.org website) for ideas only; do **not** read, copy, or link its source
into this tree — that would import GPL-3 obligations *and* its non-clean-room
provenance. vkd3d-proton and dxil-spirv (LGPL) remain fine for licensed reuse.

**Sibling projects RageForge and ScarLight — real, but treat like XSEmu.** Both
exist on GitHub and are useful *confirmation of the approach* and reading on the
RDNA2 pipeline-cache format, but they are GPL/unclear-license, early, and
game-specific. **Architecture ideas only; verify license; never ingest source.**
`nullbrik/RageForge` additionally had its first repo **taken down 2026-11-23** and
is RAGE/GTA-specific — treat its provenance as suspect.

**Decoder sourcing:** build the RDNA2 decoder from official/permissive tools only
— LLVM AMDGPU (Apache-2.0), AMD isa_spec_manager/IsaDecoder (MIT), Mesa (MIT),
AMD RGA + ISA docs — never from leaked GDK or a provenance-suspect repo.

**BCPack constant tables** (`bcpack-tables.bin` and similar) are of **unclear
provenance** in the reference layers — do not source them from leaked SDK material.
Treat them as a forbidden input until a demonstrably clean source is confirmed.

## The DRM / §1201 boundary

The game files this layer consumes must already be decrypted **by the user, from
media/licenses they own, by means outside this project**. This repo contains no
decryption, no key handling, no circumvention. That step is where IP counsel is
required — not vibes.

**Decryption vs. format work (where the line sits):**
- ❌ **Out:** anything that *defeats a protection* — decrypting the package,
  handling keys, stripping copy-protection, or reproducing the console's
  secure-boot / decrypt chain.
- ✅ **In:** parsing and decompressing data that is *already decrypted and
  unprotected* — container layout, **non-DRM** compression (BCPack / GDeflate
  texture decode), Xbox tiling/swizzle, asset formats. Ordinary interoperability
  format work.
- **Preference:** consume inputs the user has **already extracted to loose,
  readable files** where practical, so the layer never implements anything that
  could sit in a protection-defeat chain. Input contract = "decrypted, unpacked,
  readable," produced upstream by the user.

"Already unpacked" is **not** a laundering step: it does not make an unlawfully
obtained build lawful. A leaked pre-release build is forbidden input whether or
not it is decrypted (see the Forbidden list above).

_Last updated: 2026-12-06_
