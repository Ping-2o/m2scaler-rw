// m2s_pitch_probe - hand-built compressed (Interchange, type 3 / address format 5) plane
// dictionaries fed straight to IOSurfaceCreate, one mutation at a time.
// Pure userspace, own machine, small surfaces only. Private accessors via dlsym.
#include <CoreFoundation/CoreFoundation.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurface.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <limits.h>

typedef size_t (*sz_plane_fn)(IOSurfaceRef, size_t);
typedef unsigned (*u32_plane_fn)(IOSurfaceRef, size_t);

static void *g_ios;

static sz_plane_fn f_size, f_tw, f_th, f_bptd, f_wtiles, f_htiles, f_bprtd;
static u32_plane_fn f_ct, f_af;

static void load_accessors(void) {
    g_ios = dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface", RTLD_NOW);
    f_size   = (sz_plane_fn)dlsym(g_ios, "IOSurfaceGetSizeOfPlane");
    f_tw     = (sz_plane_fn)dlsym(g_ios, "IOSurfaceGetTileWidthOfPlane");
    f_th     = (sz_plane_fn)dlsym(g_ios, "IOSurfaceGetTileHeightOfPlane");
    f_bptd   = (sz_plane_fn)dlsym(g_ios, "IOSurfaceGetBytesPerTileDataOfPlane");
    f_wtiles = (sz_plane_fn)dlsym(g_ios, "IOSurfaceGetWidthInCompressedTilesOfPlane");
    f_htiles = (sz_plane_fn)dlsym(g_ios, "IOSurfaceGetHeightInCompressedTilesOfPlane");
    f_bprtd  = (sz_plane_fn)dlsym(g_ios, "IOSurfaceGetBytesPerRowOfTileDataOfPlane");
    f_ct     = (u32_plane_fn)dlsym(g_ios, "IOSurfaceGetCompressionTypeOfPlane");
    f_af     = (u32_plane_fn)dlsym(g_ios, "IOSurfaceGetAddressFormatOfPlane");
}

static CFStringRef S(const char *s) {
    return CFStringCreateWithCString(kCFAllocatorDefault, s, kCFStringEncodingUTF8);
}

static void setint(CFMutableDictionaryRef d, const char *k, long long v) {
    CFStringRef ks = S(k);
    CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &v);
    CFDictionarySetValue(d, ks, n);
    CFRelease(n); CFRelease(ks);
}

static void delkey(CFMutableDictionaryRef d, const char *k) {
    CFStringRef ks = S(k);
    CFDictionaryRemoveValue(d, ks);
    CFRelease(ks);
}

static long long getint(CFDictionaryRef d, const char *k) {
    CFStringRef ks = S(k);
    CFNumberRef n = (CFNumberRef)CFDictionaryGetValue(d, ks);
    long long v = -1;
    if (n) CFNumberGetValue(n, kCFNumberSInt64Type, &v);
    CFRelease(ks);
    return v;
}

static CFMutableDictionaryRef plane0(CFMutableDictionaryRef d) {
    CFArrayRef arr = (CFArrayRef)CFDictionaryGetValue(d, S("IOSurfacePlaneInfo"));
    if (!arr || CFArrayGetCount(arr) < 1) return NULL;
    return (CFMutableDictionaryRef)CFArrayGetValueAtIndex(arr, 0);
}

static CFMutableDictionaryRef deepcopy(CFTypeRef v) {
    return (CFMutableDictionaryRef)CFPropertyListCreateDeepCopy(
        kCFAllocatorDefault, (CFPropertyListRef)v, kCFPropertyListMutableContainersAndLeaves);
}

// Baseline CreationProperties from a CoreVideo lossless surface.
static CFMutableDictionaryRef cv_baseline(size_t w, size_t h, OSType fmt) {
    CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFMutableDictionaryRef ioProps = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(attrs, kCVPixelBufferIOSurfacePropertiesKey, ioProps);
    CFRelease(ioProps);
    CVPixelBufferRef pb = NULL;
    CVReturn err = CVPixelBufferCreate(kCFAllocatorDefault, w, h, fmt, attrs, &pb);
    CFRelease(attrs);
    if (err || !pb) { printf("  !! CVPixelBufferCreate -> %d\n", err); return NULL; }
    IOSurfaceRef s = CVPixelBufferGetIOSurface(pb);
    CFMutableDictionaryRef all = s ? IOSurfaceCopyAllValues(s) : NULL;
    CFMutableDictionaryRef cp = NULL;
    if (all) {
        CFTypeRef v = CFDictionaryGetValue(all, CFSTR("CreationProperties"));
        if (v) cp = deepcopy(v);
        CFRelease(all);
    }
    CFRelease(pb);
    return cp;
}

static void dump_surface(IOSurfaceRef s) {
    if (!s) { printf("    -> NULL (rejected)\n"); return; }
    size_t planes = IOSurfaceGetPlaneCount(s);
    printf("    -> ACCEPTED allocSize=%zu planes=%zu\n",
           IOSurfaceGetAllocSize(s), planes);
    for (size_t p = 0; p < planes; p++) {
        printf("       plane %zu: w=%zu h=%zu size=%zu bprTD=%zu bptd=%zu tw=%zu th=%zu wT=%zu hT=%zu ct=%u af=%u base=%p\n",
               p,
               IOSurfaceGetWidthOfPlane(s, p), IOSurfaceGetHeightOfPlane(s, p),
               f_size ? f_size(s, p) : 0,
               f_bprtd ? f_bprtd(s, p) : 0,
               f_bptd ? f_bptd(s, p) : 0,
               f_tw ? f_tw(s, p) : 0, f_th ? f_th(s, p) : 0,
               f_wtiles ? f_wtiles(s, p) : 0, f_htiles ? f_htiles(s, p) : 0,
               f_ct ? f_ct(s, p) : 0, f_af ? f_af(s, p) : 0,
               IOSurfaceGetBaseAddressOfPlane(s, p));
    }
}

static int g_verbose = 0;

static void dump_props(IOSurfaceRef s) {
    if (!s || !g_verbose) return;
    CFDictionaryRef all = IOSurfaceCopyAllValues(s);
    CFStringRef desc = all ? CFCopyDescription(all) : NULL;
    if (desc) {
        char buf[8192];
        if (CFStringGetCString(desc, buf, sizeof buf, kCFStringEncodingUTF8))
            printf("       props: %s\n", buf);
        CFRelease(desc);
    }
    if (all) CFRelease(all);
}

// Run one case on a deep copy of the baseline; mutate plane0 with the given key/value pairs
// (value LLONG_MIN = delete key). Returns 1 if accepted.
static int run_case(const char *name, CFMutableDictionaryRef base,
                    const char *k1, long long v1,
                    const char *k2, long long v2,
                    const char *k3, long long v3) {
    CFMutableDictionaryRef d = deepcopy(base);
    CFMutableDictionaryRef p = plane0(d);
    if (!p) { printf("  %-58s no plane0\n", name); CFRelease(d); return 0; }
    const char *ks[3] = { k1, k2, k3 };
    long long vs[3] = { v1, v2, v3 };
    for (int i = 0; i < 3; i++) {
        if (!ks[i]) continue;
        if (vs[i] == LLONG_MIN) delkey(p, ks[i]);
        else setint(p, ks[i], vs[i]);
    }
    IOSurfaceRef s = IOSurfaceCreate(d);
    printf("  %s\n", name);
    dump_surface(s);
    dump_props(s);
    int ok = s != NULL;
    if (s) CFRelease(s);
    CFRelease(d);
    return ok;
}

// Run one case that mutates a TOP-LEVEL key.
static int run_top(const char *name, CFMutableDictionaryRef base,
                   const char *k1, long long v1) {
    CFMutableDictionaryRef d = deepcopy(base);
    if (v1 == LLONG_MIN) delkey(d, k1); else setint(d, k1, v1);
    IOSurfaceRef s = IOSurfaceCreate(d);
    printf("  %s\n", name);
    dump_surface(s);
    dump_props(s);
    int ok = s != NULL;
    if (s) CFRelease(s);
    CFRelease(d);
    return ok;
}

// From-scratch compressed plane dict following CA::SurfaceUtil::create_universal_plane_dict
// (M2S docs section 9.1). tile t, bpp bits, one plane.
static CFMutableDictionaryRef build_plane(size_t W, size_t H, size_t t, size_t bpp,
                                          long long strideOverride, long long sizeOverride) {
    size_t tilesX = (W + t - 1) / t, tilesY = (H + t - 1) / t;
    size_t BT = t * t * bpp / 8;
    size_t bprTD = BT * tilesX;
    size_t data = (bprTD * tilesY + 127) & ~127UL;
    size_t hdrGroups = tilesX * 8;
    size_t hdr = (hdrGroups * tilesY + 127) & ~127UL;
    size_t planeSize = ((data + hdr) + 127) & ~127UL;
    if (strideOverride >= 0) bprTD = (size_t)strideOverride;
    if (sizeOverride >= 0) planeSize = (size_t)sizeOverride;

    CFMutableDictionaryRef d = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFMutableDictionaryRef p = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    setint(d, "IOSurfaceWidth", W);
    setint(d, "IOSurfaceHeight", H);
    setint(d, "IOSurfacePixelFormat", '&BGA');
    setint(d, "IOSurfaceAllocSize", planeSize);
    setint(d, "IOSurfaceElementWidth", 1);
    setint(d, "IOSurfaceElementHeight", 1);
    setint(d, "IOSurfacePixelSizeCastingAllowed", 1);
    setint(d, "IOSurfaceAddressFormat", 5);

    setint(p, "IOSurfacePlaneWidth", W);
    setint(p, "IOSurfacePlaneHeight", H);
    setint(p, "IOSurfacePlaneOffset", 0);
    setint(p, "IOSurfacePlaneBase", 0);
    setint(p, "IOSurfacePlaneSize", planeSize);
    setint(p, "IOSurfacePlaneElementWidth", t);
    setint(p, "IOSurfacePlaneElementHeight", t);
    setint(p, "IOSurfacePlaneBitsPerElement", bpp);
    setint(p, "IOSurfacePlaneBytesPerElement", BT);
    setint(p, "IOSurfacePlaneBytesPerTileData", BT);
    setint(p, "IOSurfacePlaneBytesPerRowOfTileData", bprTD);
    setint(p, "IOSurfacePlaneBytesPerCompressedTileHeader", 8);
    setint(p, "IOSurfacePlaneBytesPerRowOfCompressedTileHeaderGroups", hdrGroups);
    setint(p, "IOSurfacePlaneCompressedTileWidth", t);
    setint(p, "IOSurfacePlaneCompressedTileHeight", t);
    setint(p, "IOSurfacePlaneCompressionType", 3);
    setint(p, "IOSurfaceAddressFormat", 5);
    setint(p, "IOSurfacePlaneWidthInCompressedTiles", tilesX);
    setint(p, "IOSurfacePlaneHeightInCompressedTiles", tilesY);
    setint(p, "IOSurfacePlaneCompressedTileDataRegionOffset", 0);
    setint(p, "IOSurfacePlaneCompressedTileHeaderRegionOffset", data);
    setint(p, "IOSurfacePlaneHorizontalPixelOffsetWithinCompressedTileArray", 0);
    setint(p, "IOSurfacePlaneVerticalPixelOffsetWithinCompressedTileArray", 0);

    CFMutableArrayRef arr = CFArrayCreateMutable(kCFAllocatorDefault, 1, &kCFTypeArrayCallBacks);
    CFArrayAppendValue(arr, p);
    CFDictionarySetValue(d, S("IOSurfacePlaneInfo"), arr);
    CFRelease(arr); CFRelease(p);
    return d;
}

static int run_dict(const char *name, CFMutableDictionaryRef d) {
    IOSurfaceRef s = IOSurfaceCreate(d);
    printf("  %s\n", name);
    dump_surface(s);
    dump_props(s);
    int ok = s != NULL;
    if (s) CFRelease(s);
    CFRelease(d);
    return ok;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    load_accessors();
    printf("IOSurface accessors: size=%p bprtd=%p ct=%p af=%p\n",
           (void *)f_size, (void *)f_bprtd, (void *)f_ct, (void *)f_af);

    // ---- Baseline control ----
    CFMutableDictionaryRef base = cv_baseline(64, 16, '&BGA');
    if (!base) return 1;
    printf("\n== baseline: CV '&BGA' 64x16 CreationProperties ==\n");
    printf("  baseline plane0: w=%lld h=%lld bprTD=%lld bptd=%lld wT=%lld hT=%lld tw=%lld th=%lld size=%lld ct=%lld af=%lld hdrGroups=%lld hdrOff=%lld alloc=%lld\n",
           getint(plane0(base), "IOSurfacePlaneWidth"), getint(plane0(base), "IOSurfacePlaneHeight"),
           getint(plane0(base), "IOSurfacePlaneBytesPerRowOfTileData"),
           getint(plane0(base), "IOSurfacePlaneBytesPerTileData"),
           getint(plane0(base), "IOSurfacePlaneWidthInCompressedTiles"),
           getint(plane0(base), "IOSurfacePlaneHeightInCompressedTiles"),
           getint(plane0(base), "IOSurfacePlaneCompressedTileWidth"),
           getint(plane0(base), "IOSurfacePlaneCompressedTileHeight"),
           getint(plane0(base), "IOSurfacePlaneSize"),
           getint(plane0(base), "IOSurfacePlaneCompressionType"),
           getint(plane0(base), "IOSurfaceAddressFormat"),
           getint(plane0(base), "IOSurfacePlaneBytesPerRowOfCompressedTileHeaderGroups"),
           getint(plane0(base), "IOSurfacePlaneCompressedTileHeaderRegionOffset"),
           getint(base, "IOSurfaceAllocSize"));
    run_case("control (no mutation)", base, NULL,0, NULL,0, NULL,0);

    printf("\n== A. stride (IOSurfacePlaneBytesPerRowOfTileData) vs tilesX*bptd ==\n");
    for (long long mul = 1; mul <= 1024; mul *= 2) {
        char nm[128];
        snprintf(nm, sizeof nm, "stride = %lld x bptd (=tilesX*bptd*%lld)", 1024*mul, mul);
        run_case(nm, base, "IOSurfacePlaneBytesPerRowOfTileData", 1024*mul, NULL,0, NULL,0);
    }
    run_case("stride = 1024 (< tilesX*bptd = 4096)", base,
             "IOSurfacePlaneBytesPerRowOfTileData", 1024, NULL,0, NULL,0);
    run_case("stride = 4095 (one below tilesX*bptd)", base,
             "IOSurfacePlaneBytesPerRowOfTileData", 4095, NULL,0, NULL,0);
    run_case("stride = 0", base, "IOSurfacePlaneBytesPerRowOfTileData", 0, NULL,0, NULL,0);
    run_case("stride key deleted", base, "IOSurfacePlaneBytesPerRowOfTileData", LLONG_MIN, NULL,0, NULL,0);

    printf("\n== B. bytesPerTileData mutations (stride fixed at baseline 4096) ==\n");
    run_case("bptd = 2048 (stride 4096 = 2*tilesX*bptd/... )", base,
             "IOSurfacePlaneBytesPerTileData", 2048, NULL,0, NULL,0);
    run_case("bptd = 4096 (== stride)", base,
             "IOSurfacePlaneBytesPerTileData", 4096, NULL,0, NULL,0);
    run_case("bptd = 8192 (> stride)", base,
             "IOSurfacePlaneBytesPerTileData", 8192, NULL,0, NULL,0);

    printf("\n== C. tile counts vs width/height ==\n");
    run_case("tilesX = 8 (width 64 / tile16 = 4)", base,
             "IOSurfacePlaneWidthInCompressedTiles", 8, NULL,0, NULL,0);
    run_case("tilesX = 1", base, "IOSurfacePlaneWidthInCompressedTiles", 1, NULL,0, NULL,0);
    run_case("tilesX = 0", base, "IOSurfacePlaneWidthInCompressedTiles", 0, NULL,0, NULL,0);
    run_case("tilesX key deleted", base, "IOSurfacePlaneWidthInCompressedTiles", LLONG_MIN, NULL,0, NULL,0);
    run_case("tilesY = 4 (height 16 / tile16 = 1)", base,
             "IOSurfacePlaneHeightInCompressedTiles", 4, NULL,0, NULL,0);
    run_case("tilesY = 0", base, "IOSurfacePlaneHeightInCompressedTiles", 0, NULL,0, NULL,0);
    run_case("width = 128 (tilesX stays 4)", base, "IOSurfacePlaneWidth", 128, NULL,0, NULL,0);

    printf("\n== D. tile width/height ==\n");
    run_case("tileW=H=32", base, "IOSurfacePlaneCompressedTileWidth", 32,
             "IOSurfacePlaneCompressedTileHeight", 32, NULL,0);
    run_case("tileW=H=8", base, "IOSurfacePlaneCompressedTileWidth", 8,
             "IOSurfacePlaneCompressedTileHeight", 8, NULL,0);
    run_case("tileW=H=64", base, "IOSurfacePlaneCompressedTileWidth", 64,
             "IOSurfacePlaneCompressedTileHeight", 64, NULL,0);
    run_case("tileW=H=0", base, "IOSurfacePlaneCompressedTileWidth", 0,
             "IOSurfacePlaneCompressedTileHeight", 0, NULL,0);
    run_case("tileW=H=1024", base, "IOSurfacePlaneCompressedTileWidth", 1024,
             "IOSurfacePlaneCompressedTileHeight", 1024, NULL,0);

    printf("\n== E. header region fields ==\n");
    run_case("hdrGroups = 8 (< tilesX*8 = 32)", base,
             "IOSurfacePlaneBytesPerRowOfCompressedTileHeaderGroups", 8, NULL,0, NULL,0);
    run_case("hdrGroups = 1024", base,
             "IOSurfacePlaneBytesPerRowOfCompressedTileHeaderGroups", 1024, NULL,0, NULL,0);
    run_case("hdrBytesPerTile = 16 (was 8)", base,
             "IOSurfacePlaneBytesPerCompressedTileHeader", 16, NULL,0, NULL,0);
    run_case("hdrRegionOffset = 0 (== data region)", base,
             "IOSurfacePlaneCompressedTileHeaderRegionOffset", 0, NULL,0, NULL,0);
    run_case("hdrRegionOffset = 8192 (past plane size)", base,
             "IOSurfacePlaneCompressedTileHeaderRegionOffset", 8192, NULL,0, NULL,0);
    run_case("dataRegionOffset = 4096 (== hdr offset)", base,
             "IOSurfacePlaneCompressedTileDataRegionOffset", 4096, NULL,0, NULL,0);

    printf("\n== F. plane size vs stride*tilesY ==\n");
    run_case("planeSize = 1024 (stride 4096, tilesY 1)", base, "IOSurfacePlaneSize", 1024, NULL,0, NULL,0);
    run_case("planeSize = 4096 (only data, no hdr)", base, "IOSurfacePlaneSize", 4096, NULL,0, NULL,0);
    run_case("planeSize = 8192 (larger than baseline)", base, "IOSurfacePlaneSize", 8192, NULL,0, NULL,0);
    run_case("planeSize = 1", base, "IOSurfacePlaneSize", 1, NULL,0, NULL,0);
    run_case("planeSize key deleted", base, "IOSurfacePlaneSize", LLONG_MIN, NULL,0, NULL,0);
    run_case("stride 65536 + planeSize 4224 (inflated stride, small plane)", base,
             "IOSurfacePlaneBytesPerRowOfTileData", 65536, "IOSurfacePlaneSize", 4224, NULL,0);

    printf("\n== G. plane offset / allocation ==\n");
    run_case("planeOffset = allocSize (4288)", base, "IOSurfacePlaneOffset", 4288, NULL,0, NULL,0);
    run_case("planeOffset = allocSize-128, size 4224", base,
             "IOSurfacePlaneOffset", 4160, NULL,0, NULL,0);
    run_case("planeOffset = 0x100000 (huge)", base, "IOSurfacePlaneOffset", 0x100000, NULL,0, NULL,0);
    run_top("top allocSize = 1024 (< plane size)", base, "IOSurfaceAllocSize", 1024);
    run_top("top allocSize = 0", base, "IOSurfaceAllocSize", 0);
    run_top("top allocSize deleted", base, "IOSurfaceAllocSize", LLONG_MIN);
    run_top("top allocSize = 1<<20", base, "IOSurfaceAllocSize", 1<<20);

    printf("\n== H. compression type / address format ==\n");
    run_case("compType = 4 (lossy), addrFmt 5", base, "IOSurfacePlaneCompressionType", 4, NULL,0, NULL,0);
    run_case("compType = 0", base, "IOSurfacePlaneCompressionType", 0, NULL,0, NULL,0);
    run_case("compType = 5", base, "IOSurfacePlaneCompressionType", 5, NULL,0, NULL,0);
    run_case("addrFmt = 0 (plane)", base, "IOSurfaceAddressFormat", 0, NULL,0, NULL,0);
    run_case("addrFmt = 3 (plane)", base, "IOSurfaceAddressFormat", 3, NULL,0, NULL,0);
    run_top("top addrFmt = 0", base, "IOSurfaceAddressFormat", 0);
    run_top("top addrFmt deleted", base, "IOSurfaceAddressFormat", LLONG_MIN);

    printf("\n== I. from-scratch grid (tile 16, bpp 32, H=16) ==\n");
    {
        size_t widths[] = {16, 32, 64, 128, 240, 256, 512, 1024};
        for (unsigned i = 0; i < sizeof(widths)/sizeof(widths[0]); i++) {
            char nm[128];
            snprintf(nm, sizeof nm, "scratch W=%zu H=16 t=16 bpp=32 consistent", widths[i]);
            run_dict(nm, build_plane(widths[i], 16, 16, 32, -1, -1));
        }
    }
    printf("\n== J. from-scratch: stride inflated x16, plane size kept small ==\n");
    {
        size_t widths[] = {16, 64, 128, 240, 256};
        for (unsigned i = 0; i < sizeof(widths)/sizeof(widths[0]); i++) {
            size_t tilesX = (widths[i] + 15) / 16;
            size_t stride = 1024 * tilesX * 16;
            size_t small = 1024 * tilesX + 128;
            char nm[160];
            snprintf(nm, sizeof nm, "scratch W=%zu stride=%zu (=x16) planeSize=%zu", widths[i], stride, small);
            run_dict(nm, build_plane(widths[i], 16, 16, 32, (long long)stride, (long long)small));
        }
    }
    printf("\n== K. from-scratch: height 64 / tile 32 variants ==\n");
    {
        run_dict("scratch W=64 H=64 t=32 bpp=10 consistent", build_plane(64, 64, 32, 10, -1, -1));
        run_dict("scratch W=64 H=64 t=32 bpp=10 stride x8", build_plane(64, 64, 32, 10, 1280*2*8, -1));
        run_dict("scratch W=1920 H=1080 t=32 bpp=10 consistent", build_plane(1920, 1080, 32, 10, -1, -1));
        run_dict("scratch W=1920 H=1080 t=32 bpp=10 stride x4", build_plane(1920, 1080, 32, 10, 1280*60*4, -1));
    }

    printf("\n== L. multi-plane baseline ('&8v0' 64x16, mutate plane0 stride x16) ==\n");
    {
        CFMutableDictionaryRef b2 = cv_baseline(64, 16, '&8v0');
        if (b2) {
            run_case("&8v0 control", b2, NULL,0, NULL,0, NULL,0);
            run_case("&8v0 plane0 stride x16", b2,
                     "IOSurfacePlaneBytesPerRowOfTileData", 2048*16, NULL,0, NULL,0);
            run_case("&8v0 plane0 planeSize = 512", b2, "IOSurfacePlaneSize", 512, NULL,0, NULL,0);
            CFRelease(b2);
        }
    }

    printf("\n== M. stride equality: product vs individual fields (W=32 baseline) ==\n");
    {
        CFMutableDictionaryRef b32 = cv_baseline(32, 16, '&BGA');
        if (b32) {
            printf("  W=32 baseline: tilesX=%lld bptd=%lld stride=%lld\n",
                   getint(plane0(b32), "IOSurfacePlaneWidthInCompressedTiles"),
                   getint(plane0(b32), "IOSurfacePlaneBytesPerTileData"),
                   getint(plane0(b32), "IOSurfacePlaneBytesPerRowOfTileData"));
            run_case("W=32 control", b32, NULL,0, NULL,0, NULL,0);
            run_case("W=32 stride=4096 (> tilesX*bptd=2048)", b32,
                     "IOSurfacePlaneBytesPerRowOfTileData", 4096, NULL,0, NULL,0);
            run_case("W=32 bptd=2048 (stride 2048 < tilesX*bptd)", b32,
                     "IOSurfacePlaneBytesPerTileData", 2048, NULL,0, NULL,0);
            run_case("W=32 bptd=2048 stride=4096 (product consistent, fields x2)", b32,
                     "IOSurfacePlaneBytesPerTileData", 2048,
                     "IOSurfacePlaneBytesPerRowOfTileData", 4096, NULL,0);
            run_case("W=32 bptd=512 stride=1024 (product consistent, fields /2)", b32,
                     "IOSurfacePlaneBytesPerTileData", 512,
                     "IOSurfacePlaneBytesPerRowOfTileData", 1024, NULL,0);
            run_case("W=32 tilesX=1 (width/tile = 2)", b32,
                     "IOSurfacePlaneWidthInCompressedTiles", 1, NULL,0, NULL,0);
            CFRelease(b32);
        }
    }

    printf("\n== N. planeSize vs allocSize ==\n");
    run_case("planeSize=4288 (== allocSize)", base, "IOSurfacePlaneSize", 4288, NULL,0, NULL,0);
    run_case("planeSize=4224 + alloc=4224", base, "IOSurfacePlaneSize", 4224, NULL,0, NULL,0);
    run_top("planeSize=8192 + alloc=8192", base, "IOSurfaceAllocSize", 8192);
    run_case("planeSize=8192 (alloc 4288) [again]", base, "IOSurfacePlaneSize", 8192, NULL,0, NULL,0);
    run_top("planeSize=4224 + alloc=16384", base, "IOSurfaceAllocSize", 16384);

    printf("\n== O. header-group row sweep (baseline tilesX*8 = 32) ==\n");
    {
        long long vals[] = {0, 8, 16, 24, 32, 33, 64, 128, 1024};
        for (unsigned i = 0; i < sizeof(vals)/sizeof(vals[0]); i++) {
            char nm[100];
            snprintf(nm, sizeof nm, "hdrGroups = %lld", vals[i]);
            run_case(nm, base, "IOSurfacePlaneBytesPerRowOfCompressedTileHeaderGroups", vals[i], NULL,0, NULL,0);
        }
        long long hb[] = {0, 4, 8, 16, 32};
        for (unsigned i = 0; i < sizeof(hb)/sizeof(hb[0]); i++) {
            char nm[100];
            snprintf(nm, sizeof nm, "hdrBytesPerTile = %lld (hdrGroups 32)", hb[i]);
            run_case(nm, base, "IOSurfacePlaneBytesPerCompressedTileHeader", hb[i], NULL,0, NULL,0);
        }
    }

    printf("\n== P. multi-plane overlap / ordering (&8v0 64x16) ==\n");
    {
        CFMutableDictionaryRef b2 = cv_baseline(64, 16, '&8v0');
        if (b2) {
            CFArrayRef arr = (CFArrayRef)CFDictionaryGetValue(b2, S("IOSurfacePlaneInfo"));
            CFMutableDictionaryRef p1 = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(arr, 1);
            printf("  &8v0 plane1: offset=%lld base=%lld size=%lld\n",
                   getint(p1, "IOSurfacePlaneOffset"), getint(p1, "IOSurfacePlaneBase"),
                   getint(p1, "IOSurfacePlaneSize"));
            // mutate plane1 offset to 0 (overlaps plane0)
            setint(p1, "IOSurfacePlaneOffset", 0);
            setint(p1, "IOSurfacePlaneBase", 0);
            run_dict("&8v0 plane1 offset=0 (overlaps plane0)", b2);
        }
    }

    printf("\n== Q. CV-produced baselines at several widths (real producer grid) ==\n");
    {
        size_t ws[] = {32, 64, 128, 240, 256};
        for (unsigned i = 0; i < sizeof(ws)/sizeof(ws[0]); i++) {
            CFMutableDictionaryRef b = cv_baseline(ws[i], 16, '&BGA');
            if (!b) continue;
            char nm[100];
            snprintf(nm, sizeof nm, "CV &BGA %zux16 control", ws[i]);
            run_case(nm, b, NULL,0, NULL,0, NULL,0);
            CFRelease(b);
        }
    }

    printf("\n== R. from-scratch grid with corrected builder (t=16 bpp=32) ==\n");
    {
        size_t widths[] = {16, 32, 64, 65, 100, 128, 240, 256, 512};
        size_t heights[] = {16, 64};
        for (unsigned i = 0; i < sizeof(widths)/sizeof(widths[0]); i++)
            for (unsigned j = 0; j < sizeof(heights)/sizeof(heights[0]); j++) {
                char nm[128];
                snprintf(nm, sizeof nm, "scratch W=%zu H=%zu t=16 bpp=32", widths[i], heights[j]);
                run_dict(nm, build_plane(widths[i], heights[j], 16, 32, -1, -1));
            }
    }

    printf("\n== S. from-scratch tile 32 variants (bpp 10) ==\n");
    {
        struct { size_t w, h; } c[] = {{64,16},{64,32},{128,32},{1920,1080}};
        for (unsigned i = 0; i < sizeof(c)/sizeof(c[0]); i++) {
            char nm[128];
            snprintf(nm, sizeof nm, "scratch W=%zu H=%zu t=32 bpp=10", c[i].w, c[i].h);
            run_dict(nm, build_plane(c[i].w, c[i].h, 32, 10, -1, -1));
        }
    }

    printf("\n== T. verbose read-back of selected accepts ==\n");
    g_verbose = 1;
    run_case("verbose: stride key deleted", base,
             "IOSurfacePlaneBytesPerRowOfTileData", LLONG_MIN, NULL,0, NULL,0);
    run_case("verbose: hdrGroups = 8", base,
             "IOSurfacePlaneBytesPerRowOfCompressedTileHeaderGroups", 8, NULL,0, NULL,0);
    run_case("verbose: planeOffset = 0x100000", base,
             "IOSurfacePlaneOffset", 0x100000, NULL,0, NULL,0);
    run_top("verbose: allocSize deleted", base, "IOSurfaceAllocSize", LLONG_MIN);
    g_verbose = 0;

    printf("\n== U. boundary sweeps ==\n");
    {
        long long hg[] = {128, 129, 160, 192, 256, 384, 512};
        for (unsigned i = 0; i < sizeof(hg)/sizeof(hg[0]); i++) {
            char nm[100]; snprintf(nm, sizeof nm, "hdrGroups = %lld", hg[i]);
            run_case(nm, base, "IOSurfacePlaneBytesPerRowOfCompressedTileHeaderGroups", hg[i], NULL,0, NULL,0);
        }
        long long hb[] = {1, 2, 4, 8, 16, 32, 64, 128};
        for (unsigned i = 0; i < sizeof(hb)/sizeof(hb[0]); i++) {
            char nm[100]; snprintf(nm, sizeof nm, "hdrBytesPerTile = %lld", hb[i]);
            run_case(nm, base, "IOSurfacePlaneBytesPerCompressedTileHeader", hb[i], NULL,0, NULL,0);
        }
        long long bpe[] = {8, 16, 32, 64};
        for (unsigned i = 0; i < sizeof(bpe)/sizeof(bpe[0]); i++) {
            char nm[100]; snprintf(nm, sizeof nm, "BitsPerElement = %lld", bpe[i]);
            run_case(nm, base, "IOSurfacePlaneBitsPerElement", bpe[i], NULL,0, NULL,0);
        }
        run_case("ElementWidth = 8", base, "IOSurfacePlaneElementWidth", 8, NULL,0, NULL,0);
        run_case("ElementWidth = 32", base, "IOSurfacePlaneElementWidth", 32, NULL,0, NULL,0);
        run_case("width = 0", base, "IOSurfacePlaneWidth", 0, NULL,0, NULL,0);
        run_case("height = 0", base, "IOSurfacePlaneHeight", 0, NULL,0, NULL,0);
        run_case("dataRegionOffset = 128", base, "IOSurfacePlaneCompressedTileDataRegionOffset", 128, NULL,0, NULL,0);
        run_case("dataRegionOffset = 128 + hdr 4096", base,
                 "IOSurfacePlaneCompressedTileDataRegionOffset", 128, NULL,0, NULL,0);
        run_case("dataRegionOffset 128 + hdrOffset 4224", base,
                 "IOSurfacePlaneCompressedTileDataRegionOffset", 128,
                 "IOSurfacePlaneCompressedTileHeaderRegionOffset", 4224, NULL,0);
        run_case("hdrOffset = 4096+128 (data 0)", base,
                 "IOSurfacePlaneCompressedTileHeaderRegionOffset", 4224, NULL,0, NULL,0);
        run_case("hdrOffset = 4224 + planeSize 4352 + alloc 4352", base,
                 "IOSurfacePlaneCompressedTileHeaderRegionOffset", 4224,
                 "IOSurfacePlaneSize", 4352, NULL,0);
    }

    printf("\n== V. verbose: plane size storage and large alloc ==\n");
    g_verbose = 0;
    run_case("planeSize=5000 + alloc=8192", base, "IOSurfacePlaneSize", 5000, NULL,0, NULL,0);
    g_verbose = 1;
    run_case("verbose: planeSize=4288", base, "IOSurfacePlaneSize", 4288, NULL,0, NULL,0);
    run_case("verbose: planeSize=8192 + alloc=8192", base, "IOSurfacePlaneSize", 8192, NULL,0, NULL,0);
    run_top("verbose: alloc=65536", base, "IOSurfaceAllocSize", 65536);
    g_verbose = 0;
    printf("\n== V2. supplied planeSize sweep with alloc=65536 ==\n");
    {
        long long ps[] = {4224, 4225, 4288, 4290, 4352, 4608, 8192};
        for (unsigned i = 0; i < sizeof(ps)/sizeof(ps[0]); i++) {
            CFMutableDictionaryRef d = deepcopy(base);
            setint(d, "IOSurfaceAllocSize", 65536);
            CFMutableDictionaryRef p = plane0(d);
            setint(p, "IOSurfacePlaneSize", ps[i]);
            char nm[100]; snprintf(nm, sizeof nm, "planeSize=%lld alloc=65536", ps[i]);
            run_dict(nm, d);
        }
    }

    printf("\n== W. multi-plane: plane1 offset beyond allocation ==\n");
    {
        CFMutableDictionaryRef b2 = cv_baseline(64, 16, '&8v0');
        if (b2) {
            CFArrayRef arr = (CFArrayRef)CFDictionaryGetValue(b2, S("IOSurfacePlaneInfo"));
            CFMutableDictionaryRef p1 = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(arr, 1);
            setint(p1, "IOSurfacePlaneOffset", 0x100000);
            setint(p1, "IOSurfacePlaneBase", 0x100000);
            g_verbose = 0;
            run_dict("&8v0 plane1 offset=0x100000", b2);
        }
    }

    printf("\n== X. bptd / bpe isolation (W=32 baseline, stride kept = tilesX*bptd) ==\n");
    {
        CFMutableDictionaryRef b32 = cv_baseline(32, 16, '&BGA');
        if (b32) {
            long long bptd[] = {128, 256, 512, 768, 1024, 1280, 2048};
            for (unsigned i = 0; i < sizeof(bptd)/sizeof(bptd[0]); i++) {
                char nm[120];
                snprintf(nm, sizeof nm, "bptd=%lld stride=%lld (product consistent)", bptd[i], 2*bptd[i]);
                run_case(nm, b32, "IOSurfacePlaneBytesPerTileData", bptd[i],
                         "IOSurfacePlaneBytesPerRowOfTileData", 2*bptd[i], NULL,0);
            }
            long long bpe[] = {256, 512, 1024, 2048, 4096};
            for (unsigned i = 0; i < sizeof(bpe)/sizeof(bpe[0]); i++) {
                char nm[120];
                snprintf(nm, sizeof nm, "BytesPerElement=%lld (bptd 1024, stride 2048)", bpe[i]);
                run_case(nm, b32, "IOSurfacePlaneBytesPerElement", bpe[i], NULL,0, NULL,0);
            }
            long long afs[] = {0, 1, 2, 3, 4, 5, 6, 7, 255};
            for (unsigned i = 0; i < sizeof(afs)/sizeof(afs[0]); i++) {
                char nm[120];
                snprintf(nm, sizeof nm, "plane addrFmt=%lld (type 3)", afs[i]);
                run_case(nm, b32, "IOSurfaceAddressFormat", afs[i], NULL,0, NULL,0);
            }
            CFRelease(b32);
        }
    }

    printf("\n== Y. stride inflation with matching alloc/planeSize ==\n");
    run_case("stride=8192 + planeSize=8192 + alloc=8192", base,
             "IOSurfacePlaneBytesPerRowOfTileData", 8192,
             "IOSurfacePlaneSize", 8192, NULL,0);
    run_top("stride=8192 + planeSize=8192 + alloc=8192 (top)", base, "IOSurfaceAllocSize", 8192);
    {
        // combined: stride 8192, bptd 2048, tilesX 4 - product consistent but bptd > natural
        CFMutableDictionaryRef d = deepcopy(base);
        CFMutableDictionaryRef p = plane0(d);
        setint(p, "IOSurfacePlaneBytesPerTileData", 2048);
        setint(p, "IOSurfacePlaneBytesPerRowOfTileData", 8192);
        setint(p, "IOSurfacePlaneSize", 8320);
        setint(d, "IOSurfaceAllocSize", 8320);
        run_dict("stride=8192 bptd=2048 tilesX=4 planeSize=8320 alloc=8320", d);
    }
    {
        CFMutableDictionaryRef d = deepcopy(base);
        CFMutableDictionaryRef p = plane0(d);
        setint(p, "IOSurfacePlaneBytesPerRowOfTileData", 8192);
        setint(p, "IOSurfacePlaneSize", 8320);
        setint(d, "IOSurfaceAllocSize", 8320);
        run_dict("stride=8192 bptd=1024 tilesX=4 planeSize=8320 alloc=8320", d);
    }

    printf("\n== AA. tile size free? (tile changed WITH matching tilesX/Y, bptd, stride, hdr)\n");
    {
        // &BGA 64x16, bpp 32. tile 8 -> tiles 8x2, bptd 256, stride 2048, hdrGroups 64, data 4096
        CFMutableDictionaryRef d = deepcopy(base);
        CFMutableDictionaryRef p = plane0(d);
        setint(p, "IOSurfacePlaneCompressedTileWidth", 8);
        setint(p, "IOSurfacePlaneCompressedTileHeight", 8);
        setint(p, "IOSurfacePlaneWidthInCompressedTiles", 8);
        setint(p, "IOSurfacePlaneHeightInCompressedTiles", 2);
        setint(p, "IOSurfacePlaneBytesPerTileData", 256);
        setint(p, "IOSurfacePlaneBytesPerRowOfTileData", 2048);
        setint(p, "IOSurfacePlaneBytesPerRowOfCompressedTileHeaderGroups", 64);
        run_dict("tile 8, tiles 8x2, bptd 256, stride 2048, hdrGroups 64", d);
    }
    {
        CFMutableDictionaryRef d = deepcopy(base);
        CFMutableDictionaryRef p = plane0(d);
        setint(p, "IOSurfacePlaneCompressedTileWidth", 32);
        setint(p, "IOSurfacePlaneCompressedTileHeight", 32);
        setint(p, "IOSurfacePlaneWidthInCompressedTiles", 2);
        setint(p, "IOSurfacePlaneHeightInCompressedTiles", 1);
        setint(p, "IOSurfacePlaneElementWidth", 32);
        setint(p, "IOSurfacePlaneElementHeight", 32);
        setint(p, "IOSurfacePlaneBytesPerTileData", 4096);
        setint(p, "IOSurfacePlaneBytesPerRowOfTileData", 8192);
        setint(p, "IOSurfacePlaneBytesPerRowOfCompressedTileHeaderGroups", 16);
        setint(p, "IOSurfaceAllocSize", 8384);
        run_dict("tile 32, tiles 2x1, bptd 4096, stride 8192, alloc 8384", d);
    }
    {
        CFMutableDictionaryRef d = deepcopy(base);
        CFMutableDictionaryRef p = plane0(d);
        setint(p, "IOSurfacePlaneCompressedTileWidth", 64);
        setint(p, "IOSurfacePlaneCompressedTileHeight", 64);
        setint(p, "IOSurfacePlaneWidthInCompressedTiles", 1);
        setint(p, "IOSurfacePlaneHeightInCompressedTiles", 1);
        setint(p, "IOSurfacePlaneElementWidth", 64);
        setint(p, "IOSurfacePlaneElementHeight", 64);
        setint(p, "IOSurfacePlaneBytesPerTileData", 16384);
        setint(p, "IOSurfacePlaneBytesPerRowOfTileData", 16384);
        setint(p, "IOSurfacePlaneBytesPerRowOfCompressedTileHeaderGroups", 8);
        setint(p, "IOSurfaceAllocSize", 16576);
        run_dict("tile 64, tiles 1x1, bptd 16384, stride 16384, alloc 16576", d);
    }

    printf("\n== Z. 10-bit baseline ('&xv0' 64x16): bptd ceiling ==\n");
    {
        CFMutableDictionaryRef b10 = cv_baseline(64, 16, '&xv0');
        if (b10) {
            printf("  &xv0 plane0: tilesX=%lld bptd=%lld stride=%lld\n",
                   getint(plane0(b10), "IOSurfacePlaneWidthInCompressedTiles"),
                   getint(plane0(b10), "IOSurfacePlaneBytesPerTileData"),
                   getint(plane0(b10), "IOSurfacePlaneBytesPerRowOfTileData"));
            long long cand[] = {1280, 1536, 2560};
            for (unsigned i = 0; i < sizeof(cand)/sizeof(cand[0]); i++) {
                char nm[120];
                snprintf(nm, sizeof nm, "10-bit bptd=%lld stride=%lld", cand[i], 2*cand[i]);
                run_case(nm, b10, "IOSurfacePlaneBytesPerTileData", cand[i],
                         "IOSurfacePlaneBytesPerRowOfTileData", 2*cand[i], NULL,0);
            }
            run_case("10-bit stride x2 (5120)", b10, "IOSurfacePlaneBytesPerRowOfTileData", 5120, NULL,0, NULL,0);
            CFRelease(b10);
        }
    }


    printf("\n== PITCH. regular IOSurfacePlaneBytesPerRow (plane record +0x20) inflation ==\n");
    {
        long long vals[] = {128, 256, 512, 1024, 2048, 4096, 16384, 65536};
        for (unsigned i = 0; i < sizeof(vals)/sizeof(vals[0]); i++) {
            char nm[120]; snprintf(nm, sizeof nm, "plane bpr = %lld", vals[i]);
            run_case(nm, base, "IOSurfacePlaneBytesPerRow", vals[i], NULL,0, NULL,0);
        }
        run_case("plane bpr = 65536 + planeSize 4224", base,
                 "IOSurfacePlaneBytesPerRow", 65536, "IOSurfacePlaneSize", 4224, NULL,0);
        run_case("plane bpr = 65536 + alloc 65536", base,
                 "IOSurfacePlaneBytesPerRow", 65536, "IOSurfaceAllocSize", 65536, NULL,0);
        run_top("top-level BytesPerRow = 65536", base, "IOSurfaceBytesPerRow", 65536);
        CFMutableDictionaryRef b10 = cv_baseline(64, 16, '&xv0');
        if (b10) run_case("10-bit plane bpr = 65536", b10, "IOSurfacePlaneBytesPerRow", 65536, NULL,0, NULL,0);
        if (b10) CFRelease(b10);
    }


    printf("\n== PITCH2. narrow 16x16 baseline and 24-bit register max ==\n");
    {
        CFMutableDictionaryRef bn = cv_baseline(16, 16, '&BGA');
        if (bn) {
            printf("  16x16 baseline: tilesX=%lld bptd=%lld bprTD=%lld planeSize=%lld\n",
                   getint(plane0(bn), "IOSurfacePlaneWidthInCompressedTiles"),
                   getint(plane0(bn), "IOSurfacePlaneBytesPerTileData"),
                   getint(plane0(bn), "IOSurfacePlaneBytesPerRowOfTileData"),
                   getint(plane0(bn), "IOSurfacePlaneSize"));
            long long vals[] = {1024, 2048, 4096, 65536, 0xFFFFFF, 0xFFFFF000};
            for (unsigned i = 0; i < sizeof(vals)/sizeof(vals[0]); i++) {
                char nm[120]; snprintf(nm, sizeof nm, "16x16 plane bpr = %lld", vals[i]);
                run_case(nm, bn, "IOSurfacePlaneBytesPerRow", vals[i], NULL,0, NULL,0);
            }
            CFRelease(bn);
        }
        long long vals2[] = {0xFFFFFF, 0xFFFFF000, 0x100000000LL};
        for (unsigned i = 0; i < sizeof(vals2)/sizeof(vals2[0]); i++) {
            char nm[120]; snprintf(nm, sizeof nm, "64x16 plane bpr = %lld", vals2[i]);
            run_case(nm, base, "IOSurfacePlaneBytesPerRow", vals2[i], NULL,0, NULL,0);
        }
    }

    CFRelease(base);
    printf("\ndone.\n");
    return 0;
}
