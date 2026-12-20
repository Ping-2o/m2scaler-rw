#!/bin/sh
# run.sh - build the host-side probes and print how to run the device PoCs.
#
# Host probes are ordinary user-space programs: they create small IOSurface
# objects and inspect their plane dictionaries. They never issue a transform
# and never touch hardware registers.
#
# The device PoCs (*.m) are crash oracles that must be compiled into the
# DirtySlide harness (not included here) and run on a device you own.

set -eu

SDK="$(xcrun --sdk macosx --show-sdk-path)"
CC="xcrun clang"
CFLAGS="-O1 -w -isysroot ${SDK}"
IOS_FRAMEWORKS="-framework CoreFoundation -framework CoreVideo -framework IOSurface"

mkdir -p build

echo "[*] building host-side probes into ./build"

${CC} ${CFLAGS} -o build/m2s_probe        m2s_probe.c        ${IOS_FRAMEWORKS}
${CC} ${CFLAGS} -o build/m2s_parser_probe m2s_parser_probe.c ${IOS_FRAMEWORKS}
${CC} ${CFLAGS} -o build/m2s_pitch_probe  m2s_pitch_probe.c  ${IOS_FRAMEWORKS}
${CC} ${CFLAGS} -o build/m2s_offset_probe m2s_offset_probe.c ${IOS_FRAMEWORKS}
${CC} ${CFLAGS} -o build/m2s_accel_probe  m2s_accel_probe.c  ${IOS_FRAMEWORKS} \
    -F/System/Library/PrivateFrameworks -framework IOSurfaceAccelerator

echo
echo "[*] built:"
ls -1 build
echo
cat <<'EOF'
Host probes (safe, this Mac):

  ./build/m2s_probe          create CoreVideo lossless compressed surfaces
                             ('&BGA', '&8v0', '&xv0') and dump the plane layout.
  ./build/m2s_parser_probe   feed hand-built Interchange (type 3 / address
                             format 5) plane dictionaries to IOSurfaceCreate,
                             one mutation at a time.
  ./build/m2s_pitch_probe    focus on the ordinary plane pitch
                             (IOSurfacePlaneBytesPerRow): what the parser
                             accepts and what it does to the allocation.
  ./build/m2s_offset_probe   IOSurfacePlaneOffset / PlaneBase / allocation matrix,
                             multi-plane cases included.
  ./build/m2s_accel_probe    how far a crafted request gets through the
                             IOSurfaceAccelerator user-space prepare layer.

Device PoCs (must be run on a device you own):

  poc_m2s_dev.m              end-to-end type-3/af-5 pair; crash oracle.
  poc_m2s_pitch_dev.m        inflated ordinary plane pitch: read and write arms.
  poc_m2s_offset_jump.m      plane offset moves the DMA start; victim spray.
  poc_m2s_write_content.m    does the OOB row write carry source content?
  poc_m2s_offset_readback.m  create-only plane-offset readback (no DMA).
  poc_m2s_crossproc.m        XPC-assisted cross-process landing attempt.

  These are .m sources for the DirtySlide harness (UI/probe rows). That
  harness is NOT included. Build it with Xcode for iphoneos, sign it with
  your own identity, install it on your own device, and run one cell at a
  time. Each PoC logs and fsyncs before every risky transform.

  NEVER run an inflated-pitch transform on the Mac. The Mac probes above only
  create and inspect surfaces.
EOF
