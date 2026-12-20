// m2s_accel_probe - USERSpace end-to-end harness for IOSurfaceAccelerator on this Mac.
//
// Goal: see how far a crafted compressed-surface request gets through the
// IOSurfaceAccelerator userspace prepare layer, which request fields the app can
// set, and which userspace check is the real gate.
//
// SAFETY: own process only, small surfaces (<= ~64 MB total), no sudo, no kext,
// no on-disk modification of system frameworks. The accelerator is the ordinary
// one every app uses.
//
// Build:
//   clang -O1 -w -o m2s_accel_probe m2s_accel_probe.c \
//     -framework CoreFoundation -framework CoreVideo -framework IOSurface \
//     -framework IOSurfaceAccelerator -F/System/Library/PrivateFrameworks -ldl
//
// No public header for the private framework: prototypes are declared here from
// the disassembly of the macOS 27.0 IOSurfaceAccelerator binary (see
// the analysis notes for the address receipts).

#include <CoreFoundation/CoreFoundation.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurface.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

typedef struct __IOSurfaceAccelerator *IOSurfaceAcceleratorRef;
typedef int IOReturn;

// Public private-framework entry points (exported, verified with nm).
static IOReturn (*pCreate)(CFAllocatorRef, CFDictionaryRef, IOSurfaceAcceleratorRef *);
static IOReturn (*pTransform)(IOSurfaceAcceleratorRef, IOSurfaceRef, IOSurfaceRef,
                             CFDictionaryRef, void *, void *);
static IOReturn (*pTransfer)(IOSurfaceAcceleratorRef, IOSurfaceRef, IOSurfaceRef,
                            CFDictionaryRef, uintptr_t, uintptr_t, uintptr_t);
// Exported internal: builds the 0x1b0 TransformSurfaceData from (src,dst,options,mode).
static int (*pPrepare)(IOSurfaceRef, IOSurfaceRef, CFDictionaryRef, int, void *);

// Private IOSurface accessors (same accessor set used across these probes).
typedef size_t (*sz_plane_fn)(IOSurfaceRef, size_t);
typedef unsigned (*u32_plane_fn)(IOSurfaceRef, size_t);
static sz_plane_fn f_size, f_tw, f_th, f_bptd, f_wtiles, f_htiles, f_bprtd;
static u32_plane_fn f_ct, f_af;

static const char *rc_name(IOReturn r) {
    switch ((uint32_t)r) {
    case 0: return "kIOReturnSuccess";
    case 0xe00002bc: return "kIOReturnError/Unsupported?";
    case 0xe00002c2: return "kIOReturnBadMessageID?";
    case 0xe00002c7: return "kIOReturnUnsupported";
    case 0xe00002ce: return "kIOReturnBadArgument?";
    case 0xe00002c1: return "kIOReturnExclusiveAccess?";
    case 0xe00002d8: return "kIOReturnNotReady?";
    default: return "";
    }
}

static void phex(const char *tag, const void *buf, size_t n) {
    const uint8_t *b = buf;
    printf("  %s (%zu bytes):\n", tag, n);
    for (size_t i = 0; i < n; i += 16) {
        printf("   +%04zx  ", i);
        for (size_t j = 0; j < 16 && i + j < n; j++) printf("%02x ", b[i + j]);
        printf("\n");
    }
}

static void dump_surface(const char *tag, IOSurfaceRef s) {
    if (!s) { printf("  %s: NULL\n", tag); return; }
    printf("  %s: id=%u %zux%zu planes=%zu alloc=%zu bpr=%zu\n", tag,
           IOSurfaceGetID(s), IOSurfaceGetWidth(s), IOSurfaceGetHeight(s),
           IOSurfaceGetPlaneCount(s), IOSurfaceGetAllocSize(s),
           IOSurfaceGetBytesPerRow(s));
    for (size_t p = 0; p < IOSurfaceGetPlaneCount(s); p++) {
        printf("     plane %zu: w=%zu h=%zu size=%zu bprTD=%zu bptd=%zu tile=%zux%zu tiles=%zux%zu ct=%u af=%u\n",
               p, IOSurfaceGetWidthOfPlane(s, p), IOSurfaceGetHeightOfPlane(s, p),
               f_size ? f_size(s, p) : 0, f_bprtd ? f_bprtd(s, p) : 0,
               f_bptd ? f_bptd(s, p) : 0, f_tw ? f_tw(s, p) : 0, f_th ? f_th(s, p) : 0,
               f_wtiles ? f_wtiles(s, p) : 0, f_htiles ? f_htiles(s, p) : 0,
               f_ct ? f_ct(s, p) : 0, f_af ? f_af(s, p) : 0);
    }
}

static IOSurfaceRef make_cv(size_t w, size_t h, OSType fmt, CFDictionaryRef extra) {
    CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFMutableDictionaryRef ioProps = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (extra)
        CFDictionaryApplyFunction(extra, (CFDictionaryApplierFunction)
            CFDictionarySetValue, ioProps);
    CFDictionarySetValue(attrs, kCVPixelBufferIOSurfacePropertiesKey, ioProps);
    CFRelease(ioProps);
    CVPixelBufferRef pb = NULL;
    CVReturn err = CVPixelBufferCreate(kCFAllocatorDefault, w, h, fmt, attrs, &pb);
    CFRelease(attrs);
    if (err || !pb) { printf("  CVPixelBufferCreate(%zu,%zu,'%c%c%c%c') -> %d\n", w, h,
        (char)(fmt>>24),(char)(fmt>>16),(char)(fmt>>8),(char)fmt, err); return NULL; }
    IOSurfaceRef s = CVPixelBufferGetIOSurface(pb);
    if (s) CFRetain(s);
    CFRelease(pb);
    return s;
}

// ---- option-key symbol helper: many option keys are exported CFStringRef globals.
static CFStringRef optkey(const char *sym) {
    CFStringRef *p = (CFStringRef *)dlsym(RTLD_DEFAULT, sym);
    return p ? *p : NULL;
}

static void print_optkeys(void) {
    const char *names[] = {
        "kIOSurfaceAcceleratorComm", "kIOSurfaceAcceleratorHDREnable",
        "kIOSurfaceAcceleratorFixUpscaling", "kIOSurfaceAcceleratorNoPowerEarlyBail",
        "kIOSurfaceAcceleratorWriteOnlyModeRedLuma", "kIOSurfaceAcceleratorZeroFill",
        "kIOSurfaceAcceleratorUnwireSurfaceKey", "kIOSurfaceAcceleratorReadOnly",
    };
    printf("== exported option keys ==\n");
    for (unsigned i = 0; i < sizeof(names)/sizeof(names[0]); i++) {
        CFStringRef k = optkey(names[i]);
        char buf[256] = "(missing)";
        if (k) CFStringGetCString(k, buf, sizeof buf, kCFStringEncodingUTF8);
        printf("  %-42s = \"%s\"\n", names[i], buf);
    }
}

// The descriptor entry the +0x110 array element must be: a CFData of exactly 0x28 bytes.
struct desc { uint32_t type; uint32_t pad; uint64_t field_8; uint32_t fmt; uint32_t type2;
              uint64_t field_18; uint32_t fmt2; uint32_t pad2; };

static CFArrayRef make_desc_array(struct desc *d, int n) {
    CFMutableArrayRef a = CFArrayCreateMutable(kCFAllocatorDefault, n, &kCFTypeArrayCallBacks);
    for (int i = 0; i < n; i++) {
        CFDataRef data = CFDataCreate(kCFAllocatorDefault, (const UInt8 *)&d[i], 0x28);
        CFArrayAppendValue(a, data);
        CFRelease(data);
    }
    return a;
}

static void dump_transform_data(const uint8_t *d) {
    printf("  TransformSurfaceData (0x1b0):\n");
    printf("    +0x00 srcID=%u  +0x04 dstID=%u\n", *(uint32_t*)(d+0), *(uint32_t*)(d+4));
    printf("    +0x08=%016llx +0x10=%016llx +0x18=%016llx\n",
        (unsigned long long)*(uint64_t*)(d+0x08),
        (unsigned long long)*(uint64_t*)(d+0x10),
        (unsigned long long)*(uint64_t*)(d+0x18));
    printf("    +0x20 optionsflags=%016llx\n", (unsigned long long)*(uint64_t*)(d+0x20));
    printf("    +0x28=%016llx +0x30=%016llx +0x38=%016llx\n",
        (unsigned long long)*(uint64_t*)(d+0x28),
        (unsigned long long)*(uint64_t*)(d+0x30),
        (unsigned long long)*(uint64_t*)(d+0x38));
    printf("    +0x48 srcW=%u srcH=%u  +0x70 dstW=%u dstH=%u\n",
        *(uint32_t*)(d+0x48), *(uint32_t*)(d+0x4c), *(uint32_t*)(d+0x70), *(uint32_t*)(d+0x74));
    for (int i = 0; i < 4; i++) {
        const uint8_t *e = d + 0x110 + i * 0x28;
        printf("    desc[%d] @+0x%03x: type=%u f8=%016llx fmt=%#x type2=%u f18=%016llx fmt2=%#x\n",
               i, 0x110 + i*0x28, *(uint32_t*)(e+0), (unsigned long long)*(uint64_t*)(e+8),
               *(uint32_t*)(e+0x10), *(uint32_t*)(e+0x14),
               (unsigned long long)*(uint64_t*)(e+0x18), *(uint32_t*)(e+0x20));
    }
}

static void try_prepare(const char *tag, IOSurfaceRef src, IOSurfaceRef dst,
                        CFDictionaryRef opts, int mode) {
    if (!pPrepare) { printf("\n-- prepare(%s): not reachable --\n", tag); return; }
    uint8_t data[0x1b0];
    memset(data, 0, sizeof data);
    int r = pPrepare(src, dst, opts, mode, data);
    printf("\n-- prepare(%s, mode=%d) -> %#x (%s) --\n", tag, mode, r, rc_name(r));
    dump_transform_data(data);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    void *ios = dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface", RTLD_NOW);
    f_size   = (sz_plane_fn)dlsym(ios, "IOSurfaceGetSizeOfPlane");
    f_tw     = (sz_plane_fn)dlsym(ios, "IOSurfaceGetTileWidthOfPlane");
    f_th     = (sz_plane_fn)dlsym(ios, "IOSurfaceGetTileHeightOfPlane");
    f_bptd   = (sz_plane_fn)dlsym(ios, "IOSurfaceGetBytesPerTileDataOfPlane");
    f_wtiles = (sz_plane_fn)dlsym(ios, "IOSurfaceGetWidthInCompressedTilesOfPlane");
    f_htiles = (sz_plane_fn)dlsym(ios, "IOSurfaceGetHeightInCompressedTilesOfPlane");
    f_bprtd  = (sz_plane_fn)dlsym(ios, "IOSurfaceGetBytesPerRowOfTileDataOfPlane");
    f_ct     = (u32_plane_fn)dlsym(ios, "IOSurfaceGetCompressionTypeOfPlane");
    f_af     = (u32_plane_fn)dlsym(ios, "IOSurfaceGetAddressFormatOfPlane");

    void *fw = dlopen("/System/Library/PrivateFrameworks/IOSurfaceAccelerator.framework/IOSurfaceAccelerator", RTLD_NOW);
    if (!fw) { printf("dlopen accelerator failed: %s\n", dlerror()); return 1; }
    pCreate    = dlsym(fw, "IOSurfaceAcceleratorCreate");
    pTransform = dlsym(fw, "IOSurfaceAcceleratorTransformSurface");
    pTransfer  = dlsym(fw, "IOSurfaceAcceleratorTransferSurface");
    pPrepare   = dlsym(fw, "_prepareTransformBuffersAndOptions");
    // _prepareTransformBuffersAndOptions is a local symbol (not in the export trie on
    // macOS 27.0). Reach it by slide from the exported _IOSurfaceAcceleratorCreate
    // (static 0x1a3464058, prepare static 0x1a34630c0 in the macOS 27.0 image).
    if (!pPrepare && pCreate) {
        uintptr_t slide = (uintptr_t)pCreate - 0x1a3464058ULL;
        pPrepare = (int (*)(IOSurfaceRef, IOSurfaceRef, CFDictionaryRef, int, void *))
                   (0x1a34630c0ULL + slide);
    }
    printf("symbols: create=%p transform=%p transfer=%p prepare=%p\n",
           (void*)pCreate, (void*)pTransform, (void*)pTransfer, (void*)pPrepare);

    print_optkeys();

    printf("\n== IOSurfaceAcceleratorCreate ==\n");
    IOSurfaceAcceleratorRef accel = NULL;
    IOReturn cr = pCreate(kCFAllocatorDefault, NULL, &accel);
    printf("  Create(NULL props) -> %#x (%s) accel=%p\n", cr, rc_name(cr), (void*)accel);
    if (cr != 0 && !accel) return 2;

    printf("\n== surfaces ==\n");
    IOSurfaceRef bgra = make_cv(64, 16, 'BGRA', NULL);   dump_surface("BGRA (uncompressed)", bgra);
    IOSurfaceRef cBGA = make_cv(64, 16, '&BGA', NULL);   dump_surface("&BGA (lossless 32BGRA compressed)", cBGA);
    IOSurfaceRef c8v0 = make_cv(64, 16, '&8v0', NULL);   dump_surface("&8v0 (lossless 420v compressed)", c8v0);
    IOSurfaceRef yuv  = make_cv(64, 16, '420v', NULL);   dump_surface("420v (uncompressed)", yuv);
    IOSurfaceRef cBGA2 = make_cv(64, 16, '&BGA', NULL);  dump_surface("&BGA #2 (distinct object)", cBGA2);
    IOSurfaceRef bgra2 = make_cv(64, 16, 'BGRA', NULL);  dump_surface("BGRA #2 (distinct object)", bgra2);
    // chroma location attachment on the compressed surface (private kIOSurface key)
    if (c8v0) IOSurfaceSetValue(c8v0, CFSTR("IOSurfaceChromaLocationTopField"), CFSTR("Center"));

    printf("\n== end-to-end TransformSurface / TransferSurface (no options) ==\n");
    struct { const char *tag; IOSurfaceRef src, dst; } pairs[] = {
        {"compressed BGRA -> uncompressed BGRA", cBGA, bgra},
        {"compressed BGRA -> compressed BGRA",   cBGA, cBGA},
        {"uncompressed BGRA -> compressed BGRA", bgra, cBGA},
        {"compressed 420v -> compressed 420v",   c8v0, c8v0},
        {"compressed BGRA -> compressed 420v",   cBGA, c8v0},
        {"compressed 420v -> uncompressed 420v", c8v0, yuv},
        {"uncompressed 420v -> compressed 420v", yuv, c8v0},
        {"uncompressed BGRA -> uncompressed BGRA", bgra, bgra},
        {"compressed BGRA -> compressed BGRA (distinct objects)", cBGA, cBGA2},
        {"uncompressed BGRA -> uncompressed BGRA (distinct objects)", bgra, bgra2},
    };
    for (unsigned i = 0; i < sizeof(pairs)/sizeof(pairs[0]); i++) {
        if (!pairs[i].src || !pairs[i].dst) { printf("  [%s] skipped (NULL surface)\n", pairs[i].tag); continue; }
        IOReturn r1 = pTransfer(accel, pairs[i].src, pairs[i].dst, NULL, 0, 0, 0);
        printf("  TransferSurface [%s] -> %#x (%s)\n", pairs[i].tag, r1, rc_name(r1));
        IOReturn r2 = pTransform(accel, pairs[i].src, pairs[i].dst, NULL, NULL, NULL);
        printf("  TransformSurface[%s] -> %#x (%s)\n", pairs[i].tag, r2, rc_name(r2));
    }

    printf("\n== prepare-layer introspection (what the 0x1b0 request carries) ==\n");
    try_prepare("compressed->uncompressed", cBGA, bgra, NULL, 0);
    try_prepare("compressed->compressed",   cBGA, cBGA, NULL, 0);
    try_prepare("compressed->uncompressed mode=1", cBGA, bgra, NULL, 1);

    // CommApi descriptor injection: which +0x110 words can the app set?
    CFStringRef commKey = optkey("kIOSurfaceAcceleratorComm");
    if (commKey) {
        struct desc d[4];
        memset(d, 0, sizeof d);
        d[0].type = 1;                                  // -> slot 0, fmt 0x238
        d[0].field_8 = 0x1122334455667788ULL;
        d[0].field_18 = 0x99aabbccddeeff00ULL;
        d[1].type = 3; d[1].fmt = 0xdead; d[1].type2 = 2; // -> slot 2, caller fmt
        d[1].field_8 = 0x0102030405060708ULL;
        d[1].field_18 = 0x1112131415161718ULL;
        d[1].fmt2 = 0xbeef;
        d[2].type = 4; d[2].fmt = 0xcafe; d[2].type2 = 3; // -> slot 3
        d[2].field_8 = 0;
        d[2].field_18 = 0x40;                            // a stride-like word
        d[3].type = 2;                                  // -> slot 1, fmt 0x9008
        d[3].field_8 = 0x200;
        d[3].field_18 = 0x400;

        CFArrayRef arr = make_desc_array(d, 4);
        CFMutableDictionaryRef opts = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(opts, commKey, arr);
        printf("\n== CommApi descriptor injection (key \"%s\") ==\n",
               CFStringGetCStringPtr(commKey, kCFStringEncodingUTF8) ?: "?");
        try_prepare("CommApi 4 descriptors", cBGA, bgra, opts, 0);
        IOReturn r = pTransfer(accel, cBGA, bgra, opts, 0, 0, 0);
        printf("  TransferSurface with CommApi -> %#x (%s)\n", r, rc_name(r));
        CFRelease(opts);
        CFRelease(arr);

        // Isolate: empty array, then one all-zero type-1 descriptor.
        CFArrayRef empty = CFArrayCreate(kCFAllocatorDefault, NULL, 0, &kCFTypeArrayCallBacks);
        CFMutableDictionaryRef o2 = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(o2, commKey, empty);
        IOReturn r2 = pTransfer(accel, cBGA, bgra, o2, 0, 0, 0);
        printf("  TransferSurface with CommApi=empty array -> %#x (%s)\n", r2, rc_name(r2));
        CFRelease(o2); CFRelease(empty);

        struct desc one; memset(&one, 0, sizeof one); one.type = 1;
        CFArrayRef a1 = make_desc_array(&one, 1);
        CFMutableDictionaryRef o3 = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(o3, commKey, a1);
        IOReturn r3 = pTransfer(accel, cBGA, bgra, o3, 0, 0, 0);
        printf("  TransferSurface with CommApi=1 zero type-1 descriptor -> %#x (%s)\n", r3, rc_name(r3));
        CFRelease(o3); CFRelease(a1);
    } else {
        printf("\n  kIOSurfaceAcceleratorComm symbol not found\n");
    }

    if (bgra) CFRelease(bgra);
    if (cBGA) CFRelease(cBGA);
    if (c8v0) CFRelease(c8v0);
    if (yuv) CFRelease(yuv);
    if (cBGA2) CFRelease(cBGA2);
    if (bgra2) CFRelease(bgra2);
    if (accel) CFRelease((CFTypeRef)accel);
    return 0;
}
