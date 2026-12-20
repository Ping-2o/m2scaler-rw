# M2Scaler r/w

### One app-controlled field, one hardware row walk

A compressed IOSurface carries a pitch that the application can set. The
IOSurface parser accepts it without recomputing the allocation. The
AppleM2ScalerCSC hardware then programs its scaler pitch registers from that
same value and walks tile rows as `base + k * pitch`, with no total-length
register to stop it. When the allocation is smaller than the walk, the rows
cross the single DART guard page and land in the next DMA mapping of the shared
dart-scaler IOVA space.

This repository contains the probes and crash oracles we used to observe that
behaviour, on hardware we own. It is not an exploit and it is not a CVE claim.

The name is `m2scaler-rw` because a repository or folder name cannot contain
`/`. Read it as "M2Scaler read/write".

---

## Context

`AppleM2ScalerCSCDriver` is the kernel driver behind `IOSurfaceAccelerator`, the
MSR-based scaler block used for pixel-format conversion, scaling and copy on
Apple silicon. A sandboxed application can open the user client and submit a
`TransferSurface` request without a daemon and without special entitlements.
Earlier work established that an app can drive real hardware DMA through that
path.

This repository narrows the question to one property of the transfer: the
relationship between

- the **ordinary plane pitch** stored in the IOSurface plane record
  (`IOSurfacePlaneBytesPerRow`),
- the **allocation** the IOSurface parser actually creates, and
- the **pitch registers** the scaler hardware programs before it walks rows.

The short answer is that nothing in that chain reconciles the three.

---

## The object: an Interchange compressed surface

The planes used here are Interchange-compressed:

- plane **compression type 3**
- plane **address format 5**

They can be produced two ways.

**Through CoreVideo lossless pixel formats.** `CVPixelBufferCreate` with one of
the lossless formats gives an IOSurface whose plane dictionary is already in
the shape we want:

| FourCC | Pixel description |
|---|---|
| `&BGA` | 32-bit BGRA |
| `&8v0` | two-plane 8-bit video-range |
| `&xv0` | 10-bit extended-range |

**Or by hand.** `IOSurfaceCreate` accepts a `CreationProperties` dictionary
containing an `IOSurfacePlaneInfo` array. A minimal single-plane entry looks
like this (keys abridged):

```
IOSurfacePlaneInfo = [
  {
    IOSurfacePlaneWidth                     = 64;
    IOSurfacePlaneHeight                    = 16;
    IOSurfacePlaneBytesPerElement           = 4;
    IOSurfacePlaneBytesPerRow               = <app-chosen>;   // ordinary pitch
    IOSurfacePlaneSize                      = 4224;
    IOSurfacePlaneCompressionType           = 3;              // Interchange
    IOSurfacePlaneAddressFormat             = 5;
    IOSurfacePlaneTileWidth                 = 16;
    IOSurfacePlaneTileHeight                = 16;
    IOSurfacePlaneBytesPerTileData          = 1024;
    IOSurfacePlaneWidthInCompressedTiles    = 4;
    IOSurfacePlaneHeightInCompressedTiles   = 1;
    IOSurfacePlaneBytesPerRowOfTileData     = 4096;
    IOSurfacePlaneBytesPerRowOfCompressedTileHeaderGroups = 32;
    IOSurfacePlaneBytesPerCompressedTileHeader           = 32;
    IOSurfacePlaneCompressedTileDataRegionOffset         = 128;
  }
]
```

The parser validates a great deal of internal consistency: tile counts, header
group sizes, tile-data stride, region offsets, multi-plane bounds. It does
**not** derive the allocation from `IOSurfacePlaneBytesPerRow`. The host-side
`m2s_pitch_probe` and `m2s_offset_probe` show the same plane being accepted
with a pitch far above the natural value while `IOSurfaceAllocSize` stays
exactly where the tile geometry put it.

That is the first half of the bug: **a field the app controls is not part of
the allocation decision, but is part of the later DMA decision.**

---

## The mechanism

Four links, each observed separately.

### 1. The parser trusts the pitch

`IOSurfaceCreate` stores the supplied `IOSurfacePlaneBytesPerRow` in the plane
record and returns a surface whose allocation is sized by the compressed tile
geometry, not by `rows × pitch`. The app can therefore hold a surface that is
internally inconsistent: a small mapping with a very large declared pitch.

### 2. The driver programs that pitch

When a transfer is prepared, `AppleM2ScalerCSCDriver` reads the plane pitch and
writes it into the MSR scaler pitch registers:

```
SRC pitch   MSR 0x258 / 0x25c / 0x260
DST pitch   MSR 0x3c0 / 0x3c4 / 0x3c8
```

The row and column registers are plane-derived and pass through an
active-window check. The pitch is not reconciled against the plane size or the
allocation.

### 3. The hardware walks rows with no total-length register

The scaler iterates tile rows as:

```
row_k_address = plane_base + k * pitch        k = 0 .. rows-1
```

There is no register that says "stop after N bytes". The pitch *is* the row
advance, and the row count comes from the plane height. A large pitch therefore
produces a large address range even when the mapping is tiny.

### 4. The guard page is one page

Each surface DMA mapping in the shared dart-scaler IOVA space is followed by a
single DART guard page. Once `k * pitch` exceeds the mapping, the next row is no
longer in the surface. It is in whatever mapping the allocator placed next --
another surface, a victim, or the guard page itself. Hitting the guard page
faults and panics; landing in a neighbour does not.

The IOVA space here is the shared dart-scaler space (mapper 0). The walk stays
inside surface DMA mappings.

---

## The two arms

The same mis-programmed pitch gives two observables.

**Read arm.** With the inflated pitch on the *source* surface, the scaler reads
rows past the source mapping and writes them into a normal, app-readable
destination. The destination then contains neighbour data verbatim. This is
the "r" in the name: an out-of-bounds read that is returned to userspace in a
surface we can read.

**Write arm.** With the inflated pitch on the *destination*, the scaler decodes
source rows and places them at `base + k * pitch`. Rows that cross the mapping
land in neighbouring DMA mappings. This is the "w" in the name. The content is
decoded source data, not arbitrary bytes: the write is real but the payload is
constrained by what the scaler produces.

`poc_m2s_pitch_dev.m` runs both arms with bounded cells.
`poc_m2s_write_content.m` asks whether the out-of-bounds write carries
source-derived content. `poc_m2s_offset_jump.m` checks that a plane offset
moves the programmed DMA start and whether a sprayed victim surface is touched.
`poc_m2s_crossproc.m` is an attempt at a cross-process landing assisted by an
XPC service.

---

## What is demonstrated, and what is not

We want the boundary to be as clear as the result.

| Claim | Status |
|---|---|
| The IOSurface parser accepts an app-controlled plane pitch without growing the allocation | Demonstrated on the host probes |
| The scaler programs that pitch into the MSR pitch registers | Observed in the device runs and in the driver path |
| Rows are walked at `base + k * pitch` with no total-length register | Observed |
| A row walk can cross the one-page DART guard and reach a neighbouring surface DMA mapping | Observed in the write/read arms |
| The read arm returns neighbour data verbatim into a readable destination | Observed |
| The write arm places decoded source rows past the mapping | Observed |
| Kernel memory is reachable | **Not claimed, not observed** |
| A cross-process target is demonstrated | **Not demonstrated** -- attempted in `poc_m2s_crossproc.m` |
| A CVE or a specific Apple advisory maps to this | **Not confirmed** -- no attribution |

The primitive is confined to surface DMA mappings in the dart-scaler IOVA
space (mapper 0). It is a memory-safety weakness in how pitch, allocation and
hardware programming are reconciled. It is not, in what we have shown, a
kernel read/write primitive.

---

## Requirements

- A Mac with Xcode command-line tools, for the host-side probes.
- An arm64e Apple device you own, running a recent iOS, for the device PoCs.
- The DirtySlide harness to host the `.m` probes. The harness is not included
  in this repository.

## Build and run

Host probes (safe; no transforms, no hardware registers):

```sh
./run.sh
./build/m2s_probe
./build/m2s_parser_probe
./build/m2s_pitch_probe
./build/m2s_offset_probe
./build/m2s_accel_probe
```

`run.sh` compiles each `.c` file with `xcrun clang` against the macOS SDK.
`m2s_accel_probe` additionally links the private `IOSurfaceAccelerator`
framework from `/System/Library/PrivateFrameworks`.

Device PoCs are `.m` sources for the DirtySlide harness. Build the harness with
Xcode for `iphoneos`, sign it with your own identity, install it on your own
device, and run one cell at a time. Every risky transform is logged and
`fsync`ed before it is issued, so the last line survives a panic.

**Never run an inflated-pitch transform on the Mac.** The host probes only
create and inspect surfaces.

---

## Files

| File | Kind | Purpose |
|---|---|---|
| `m2s_probe.c` | host | Create CV lossless surfaces and dump plane layout |
| `m2s_parser_probe.c` | host | Hand-built plane dictionaries, one mutation at a time |
| `m2s_pitch_probe.c` | host | Ordinary plane pitch acceptance and allocation behaviour |
| `m2s_offset_probe.c` | host | Plane offset / base / allocation matrix, multi-plane |
| `m2s_accel_probe.c` | host | User-space IOSurfaceAccelerator prepare-layer reach |
| `poc_m2s_dev.m` | device | End-to-end type-3/af-5 pair; crash oracle |
| `poc_m2s_pitch_dev.m` | device | Inflated ordinary pitch, read and write arms |
| `poc_m2s_offset_jump.m` | device | Plane offset moves DMA start; victim spray |
| `poc_m2s_write_content.m` | device | Does the OOB row write carry source content? |
| `poc_m2s_offset_readback.m` | device | Create-only offset readback, no DMA |
| `poc_m2s_crossproc.m` | device | XPC-assisted cross-process landing attempt |
| `run.sh` | host | Build the probes and print usage |

---

## Safety and scope

These are crash oracles and research probes, not weapons. They contain no
payload, no persistence and no kernel read/write. They allocate small surfaces,
issue a bounded number of transforms, and stop.

Run them only on hardware you own and are allowed to test. A guard-page hit is
expected to panic the device; treat that as a result, not an accident.

We have not tested this against any system we do not own.

## Disclosure

There is no CVE, no advisory and no vendor attribution for this work at the
time of publication. We are publishing the mechanism and the probes as
research, not as a claim of a specific vulnerability class or severity. If a
vendor maps this to an advisory later, that mapping is theirs to make.

## How this was produced

This work was produced by an agentic system: autonomous AI agents performed
the analysis, wrote the probes and wrote this document, with no human
line-by-line authoring pass. Expect slop. Every claim here is meant to be
checkable against the source in this repository and re-runnable on your own
hardware.

It is published for educational and research purposes only, on hardware the
owner owns.

## License

No license is granted. The files are published for reading and for
reproduction on hardware you own.
