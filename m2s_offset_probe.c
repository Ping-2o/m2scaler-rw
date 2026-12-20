// m2s_offset_probe - acceptance matrix for compressed (Interchange, type 3 / address
// format 5) plane dictionaries on macOS IOSurface, focused on IOSurfacePlaneOffset,
// its interaction with the ordinary plane pitch (IOSurfacePlaneBytesPerRow) and with
// the allocation (IOSurfaceAllocSize), plus multi-plane and top-level IOSurfaceOffset.
//
// Extends m2s_pitch_probe.c. Pure userspace, in-process surface creation only,
// one small surface at a time (<= 4 MiB), no transform calls, no kernel entry points
// beyond the ordinary IOSurfaceCreate ioctl that any app may issue. Private accessors
// via dlsym. A pointer is read for every plane; memory is only written inside the
// surface's own reported allocation (calibration cases).
#include <CoreFoundation/CoreFoundation.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurface.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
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

static CFMutableDictionaryRef plane_at(CFMutableDictionaryRef d, int idx) {
    CFStringRef ks = S("IOSurfacePlaneInfo");
    CFArrayRef arr = (CFArrayRef)CFDictionaryGetValue(d, ks);
    CFMutableDictionaryRef p = NULL;
    if (arr && CFArrayGetCount(arr) > (CFIndex)idx)
        p = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(arr, idx);
    CFRelease(ks);
    return p;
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

// One accepted surface: allocation, surface base, and for every plane its base
// address and the delta from the surface base (== the applied plane offset).
static void dump_surface(IOSurfaceRef s) {
    if (!s) { printf("    -> NULL (rejected)\n"); return; }
    size_t planes = IOSurfaceGetPlaneCount(s);
    size_t alloc = IOSurfaceGetAllocSize(s);
    char *sb = (char *)IOSurfaceGetBaseAddress(s);
    printf("    -> ACCEPTED allocSize=%zu planes=%zu surfBase=%p\n", alloc, planes, (void *)sb);
    for (size_t p = 0; p < planes; p++) {
        char *pb = (char *)IOSurfaceGetBaseAddressOfPlane(s, p);
        long long delta = (sb && pb) ? (long long)(pb - sb) : -1;
        printf("       plane %zu: w=%zu h=%zu size=%zu bprTD=%zu bptd=%zu bpr=%zu "
               "wT=%zu hT=%zu ct=%u af=%u base=%p delta=%lld\n",
               p,
               IOSurfaceGetWidthOfPlane(s, p), IOSurfaceGetHeightOfPlane(s, p),
               f_size ? f_size(s, p) : 0,
               f_bprtd ? f_bprtd(s, p) : 0,
               f_bptd ? f_bptd(s, p) : 0,
               IOSurfaceGetBytesPerRowOfPlane(s, p),
               f_wtiles ? f_wtiles(s, p) : 0, f_htiles ? f_htiles(s, p) : 0,
               f_ct ? f_ct(s, p) : 0, f_af ? f_af(s, p) : 0,
               (void *)pb, delta);
    }
}

static int g_calibrate = 0;

// Write 16 bytes at planeBase + 4096 and read them back, only when that address is
// provably inside the surface's own reported allocation. Never touches memory
// outside the mapping.
static void calibrate(IOSurfaceRef s) {
    if (!s) return;
    size_t alloc = IOSurfaceGetAllocSize(s);
    size_t planes = IOSurfaceGetPlaneCount(s);
    char *sb = (char *)IOSurfaceGetBaseAddress(s);
    for (size_t p = 0; p < planes; p++) {
        char *pb = (char *)IOSurfaceGetBaseAddressOfPlane(s, p);
        if (!sb || !pb) continue;
        long long delta = (long long)(pb - sb);
        if (delta < 0) continue;
        if ((size_t)delta + 4096 + 16 > alloc) {
            printf("       CALIBRATE plane %zu: skipped (delta=%lld +4096 outside alloc=%zu)\n",
                   p, delta, alloc);
            continue;
        }
        if (IOSurfaceLock(s, 0, NULL) != 0) {
            printf("       CALIBRATE plane %zu: lock failed\n", p);
            continue;
        }
        volatile uint32_t *w = (volatile uint32_t *)(pb + 4096);
        const uint32_t magic = 0x4F46464DU; // 'OFFM'
        w[0] = magic; w[1] = (uint32_t)p; w[2] = (uint32_t)delta; w[3] = 0xA5A5A5A5u;
        uint32_t r0 = w[0], r1 = w[1], r2 = w[2], r3 = w[3];
        IOSurfaceUnlock(s, 0, NULL);
        printf("       CALIBRATE plane %zu: wrote at base+%zu (delta=%lld alloc=%zu) "
               "-> readback %08x %08x %08x %08x %s\n",
               p, (size_t)delta + 4096, delta, alloc, r0, r1, r2, r3,
               (r0 == magic && r3 == 0xA5A5A5A5u) ? "OK (inside own mapping)" : "MISMATCH");
    }
}

typedef struct { const char *k; long long v; } KV;

static void apply_kv(CFMutableDictionaryRef d, int n, const KV *kv) {
    for (int i = 0; i < n; i++) {
        if (kv[i].v == LLONG_MIN) delkey(d, kv[i].k);
        else setint(d, kv[i].k, kv[i].v);
    }
}

static int finish(const char *name, CFMutableDictionaryRef d) {
    IOSurfaceRef s = IOSurfaceCreate(d);
    printf("  %s\n", name);
    dump_surface(s);
    if (g_calibrate) calibrate(s);
    int ok = s != NULL;
    if (s) CFRelease(s);
    CFRelease(d);
    return ok;
}

static int run_plane_kv(const char *name, CFMutableDictionaryRef base,
                        int planeIdx, int n, const KV *kv) {
    CFMutableDictionaryRef d = deepcopy(base);
    CFMutableDictionaryRef p = plane_at(d, planeIdx);
    if (!p) { printf("  %-64s no plane%d\n", name, planeIdx); CFRelease(d); return 0; }
    apply_kv(p, n, kv);
    return finish(name, d);
}

static int run_top_kv(const char *name, CFMutableDictionaryRef base, int n, const KV *kv) {
    CFMutableDictionaryRef d = deepcopy(base);
    apply_kv(d, n, kv);
    return finish(name, d);
}

// Mutate a plane dictionary AND top-level keys in the same case.
static int run_both_kv(const char *name, CFMutableDictionaryRef base, int planeIdx,
                       int nTop, const KV *topKV, int nPlane, const KV *planeKV) {
    CFMutableDictionaryRef d = deepcopy(base);
    apply_kv(d, nTop, topKV);
    if (nPlane) {
        CFMutableDictionaryRef p = plane_at(d, planeIdx);
        if (!p) { printf("  %-64s no plane%d\n", name, planeIdx); CFRelease(d); return 0; }
        apply_kv(p, nPlane, planeKV);
    }
    return finish(name, d);
}

static void print_plane_summary(const char *tag, CFDictionaryRef d, int idx) {
    CFMutableDictionaryRef p = plane_at((CFMutableDictionaryRef)d, idx);
    if (!p) { printf("  %s plane%d: (absent)\n", tag, idx); return; }
    printf("  %s plane%d: offset=%lld base=%lld size=%lld bpr=%lld bprTD=%lld bptd=%lld "
           "w=%lld h=%lld tile=%lldx%lld tiles=%lldx%lld ct=%lld\n",
           tag, idx,
           getint(p, "IOSurfacePlaneOffset"), getint(p, "IOSurfacePlaneBase"),
           getint(p, "IOSurfacePlaneSize"), getint(p, "IOSurfacePlaneBytesPerRow"),
           getint(p, "IOSurfacePlaneBytesPerRowOfTileData"),
           getint(p, "IOSurfacePlaneBytesPerTileData"),
           getint(p, "IOSurfacePlaneWidth"), getint(p, "IOSurfacePlaneHeight"),
           getint(p, "IOSurfacePlaneCompressedTileWidth"),
           getint(p, "IOSurfacePlaneCompressedTileHeight"),
           getint(p, "IOSurfacePlaneWidthInCompressedTiles"),
           getint(p, "IOSurfacePlaneHeightInCompressedTiles"),
           getint(p, "IOSurfacePlaneCompressionType"));
}

static void print_top_summary(const char *tag, CFDictionaryRef d) {
    printf("  %s top: alloc=%lld bpr=%lld addrFmt=%lld offset=%lld\n", tag,
           getint(d, "IOSurfaceAllocSize"), getint(d, "IOSurfaceBytesPerRow"),
           getint(d, "IOSurfaceAddressFormat"), getint(d, "IOSurfaceOffset"));
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    load_accessors();
    printf("IOSurface accessors: size=%p bprtd=%p ct=%p af=%p\n",
           (void *)f_size, (void *)f_bprtd, (void *)f_ct, (void *)f_af);

    CFMutableDictionaryRef b64 = cv_baseline(64, 16, '&BGA');
    CFMutableDictionaryRef b16 = cv_baseline(16, 16, '&BGA');
    if (!b64) return 1;

    printf("\n== baseline 64x16 '&BGA' ==\n");
    print_plane_summary("b64", b64, 0);
    print_top_summary("b64", b64);
    if (b16) {
        printf("\n== baseline 16x16 '&BGA' ==\n");
        print_plane_summary("b16", b16, 0);
        print_top_summary("b16", b16);
    }

    {
        CFStringRef desc = CFCopyDescription(b64);
        if (desc) {
            char buf[8192];
            if (CFStringGetCString(desc, buf, sizeof buf, kCFStringEncodingUTF8))
                printf("\n== full 64x16 baseline CreationProperties ==\n%s\n", buf);
            CFRelease(desc);
        }
    }

    // ---------------------------------------------------------------- A
    printf("\n== A. IOSurfacePlaneOffset sweep, 64x16 (planeSize 4224, alloc 4288) ==\n");
    {
        long long offs[] = {0, 128, 4096, 4224, 0x100000, 0x1000000, 0xFFFFFFFFLL};
        for (unsigned i = 0; i < sizeof(offs)/sizeof(offs[0]); i++) {
            char nm[128];
            snprintf(nm, sizeof nm, "b64 planeOffset = 0x%llx", offs[i]);
            KV kv[] = {{"IOSurfacePlaneOffset", offs[i]}};
            run_plane_kv(nm, b64, 0, 1, kv);
        }
        KV kv1[] = {{"IOSurfacePlaneOffset", 0x100000}, {"IOSurfacePlaneSize", 4288}};
        run_plane_kv("b64 planeOffset = 0x100000 + planeSize 4288 (== alloc)", b64, 0, 2, kv1);
        KV kv2[] = {{"IOSurfacePlaneOffset", 0xFFFFFFFFLL}, {"IOSurfacePlaneSize", 4288}};
        run_plane_kv("b64 planeOffset = 0xFFFFFFFF + planeSize 4288", b64, 0, 2, kv2);
    }

    // ---------------------------------------------------------------- B
    printf("\n== B. IOSurfacePlaneOffset sweep, 16x16 (planeSize 1152, alloc 1152) ==\n");
    if (b16) {
        long long offs[] = {0, 128, 1152, 4096, 0x100000, 0x1000000, 0xFFFFFFFFLL};
        for (unsigned i = 0; i < sizeof(offs)/sizeof(offs[0]); i++) {
            char nm[128];
            snprintf(nm, sizeof nm, "b16 planeOffset = 0x%llx", offs[i]);
            KV kv[] = {{"IOSurfacePlaneOffset", offs[i]}};
            run_plane_kv(nm, b16, 0, 1, kv);
        }
    }

    // ---------------------------------------------------------------- C
    printf("\n== C. planeOffset + inflated ordinary pitch (IOSurfacePlaneBytesPerRow) ==\n");
    {
        KV c1[] = {{"IOSurfacePlaneOffset", 0x100000}, {"IOSurfacePlaneBytesPerRow", 65536}};
        run_plane_kv("b64 offset 0x100000 + bpr 65536", b64, 0, 2, c1);
        KV c2[] = {{"IOSurfacePlaneOffset", 0x100000}, {"IOSurfacePlaneBytesPerRow", 0xFFFFFF}};
        run_plane_kv("b64 offset 0x100000 + bpr 0xFFFFFF", b64, 0, 2, c2);
        KV c3[] = {{"IOSurfacePlaneOffset", 0xFFFFFFFFLL}, {"IOSurfacePlaneBytesPerRow", 65536}};
        run_plane_kv("b64 offset 0xFFFFFFFF + bpr 65536", b64, 0, 2, c3);
        KV c4[] = {{"IOSurfacePlaneBytesPerRow", 65536}};
        run_plane_kv("b64 offset 0 (control) + bpr 65536", b64, 0, 1, c4);
        if (b16) {
            KV c5[] = {{"IOSurfacePlaneOffset", 0x100000}, {"IOSurfacePlaneBytesPerRow", 65536}};
            run_plane_kv("b16 offset 0x100000 + bpr 65536", b16, 0, 2, c5);
            KV c6[] = {{"IOSurfacePlaneOffset", 0x100000}, {"IOSurfacePlaneBytesPerRow", 0x100000000LL}};
            run_plane_kv("b16 offset 0x100000 + bpr 2^32", b16, 0, 2, c6);
        }
    }

    // ---------------------------------------------------------------- D
    printf("\n== D. planeSize / top-level allocSize combinations with offset ==\n");
    {
        KV d1p[] = {{"IOSurfacePlaneOffset", 0x100000}};
        KV d1t[] = {{"IOSurfaceAllocSize", 65536}};
        run_both_kv("b64 offset 0x100000 + TOP alloc 65536", b64, 0, 1, d1t, 1, d1p);
        KV d2p[] = {{"IOSurfacePlaneOffset", 0x1000000}};
        run_both_kv("b64 offset 0x1000000 + TOP alloc 65536", b64, 0, 1, d1t, 1, d2p);
        KV d3p[] = {{"IOSurfacePlaneOffset", 0x1000000}, {"IOSurfacePlaneSize", 1152}};
        run_both_kv("b64 offset 0x1000000 + planeSize 1152 (below computed extent)", b64, 0, 0, NULL, 2, d3p);
        if (b16) {
            KV d4t[] = {{"IOSurfaceAllocSize", 16384}};
            KV d4p[] = {{"IOSurfacePlaneOffset", 0x1000000}};
            run_both_kv("b16 offset 0x1000000 + TOP alloc 16384", b16, 0, 1, d4t, 1, d4p);
            KV d5p[] = {{"IOSurfacePlaneOffset", 0x100000}, {"IOSurfacePlaneBytesPerRow", 65536}};
            run_both_kv("b16 offset 0x100000 + TOP alloc 16384 + bpr 65536", b16, 0, 1, d4t, 2, d5p);
            KV d6p[] = {{"IOSurfacePlaneSize", 8192}};
            KV d6t[] = {{"IOSurfaceAllocSize", 65536}};
            run_both_kv("b16 planeSize 8192 + TOP alloc 65536", b16, 0, 1, d6t, 1, d6p);
            KV d7t[] = {{"IOSurfaceAllocSize", 1024}};
            run_both_kv("b16 TOP alloc 1024 (< plane 1152)", b16, 0, 1, d7t, 0, NULL);
        }
    }

    // ---------------------------------------------------------------- E
    printf("\n== E. multi-plane '&8v0' (plane 1 offsets) ==\n");
    {
        CFMutableDictionaryRef b2 = cv_baseline(64, 16, '&8v0');
        if (b2) {
            print_plane_summary("b8v0", b2, 0);
            print_plane_summary("b8v0", b2, 1);
            print_top_summary("b8v0", b2);
            run_plane_kv("b8v0 control", b2, 1, 0, NULL);
            KV e1[] = {{"IOSurfacePlaneOffset", 4096}, {"IOSurfacePlaneBase", 4096}};
            run_plane_kv("b8v0 plane1 offset=4096 base=4096", b2, 1, 2, e1);
            KV e2[] = {{"IOSurfacePlaneOffset", 0x10000}, {"IOSurfacePlaneBase", 0x10000}};
            run_plane_kv("b8v0 plane1 offset=0x10000 base=0x10000", b2, 1, 2, e2);
            KV e3[] = {{"IOSurfacePlaneOffset", 0x100000}, {"IOSurfacePlaneBase", 0x100000}};
            run_plane_kv("b8v0 plane1 offset=0x100000 base=0x100000", b2, 1, 2, e3);
            KV e4[] = {{"IOSurfacePlaneOffset", 8192}, {"IOSurfacePlaneBase", 8192}};
            run_plane_kv("b8v0 plane1 offset=8192 base=8192", b2, 1, 2, e4);
            KV e5[] = {{"IOSurfacePlaneOffset", 0x1000}};
            run_plane_kv("b8v0 plane0 offset=0x1000 (plane1 stays)", b2, 0, 1, e5);
            KV e6[] = {{"IOSurfacePlaneOffset", 0x100000}};
            KV e7[] = {{"IOSurfacePlaneOffset", 0x100000 + 2560}};
            {
                CFMutableDictionaryRef d = deepcopy(b2);
                CFMutableDictionaryRef p0 = plane_at(d, 0);
                CFMutableDictionaryRef p1 = plane_at(d, 1);
                apply_kv(p0, 1, e6);
                apply_kv(p1, 1, e7);
                finish("b8v0 plane0 offset=0x100000 + plane1 offset=0x100000+2560", d);
            }
            CFRelease(b2);
        }
    }

    // ---------------------------------------------------------------- F
    printf("\n== F. top-level IOSurfaceOffset ==\n");
    {
        KV f1[] = {{"IOSurfaceOffset", 0x100000}};
        run_top_kv("b64 top IOSurfaceOffset = 0x100000", b64, 1, f1);
        {
            CFMutableDictionaryRef d = deepcopy(b64);
            setint(d, "IOSurfaceOffset", 0x100000);
            setint(plane_at(d, 0), "IOSurfacePlaneOffset", 0x100000);
            finish("b64 top IOSurfaceOffset = 0x100000 + planeOffset 0x100000", d);
        }
        KV f3[] = {{"IOSurfaceOffset", 0xFFFFFFFFLL}};
        run_top_kv("b64 top IOSurfaceOffset = 0xFFFFFFFF", b64, 1, f3);
    }

    // ---------------------------------------------------------------- G
    printf("\n== G. large TOP allocSize with small plane, and in-mapping calibration ==\n");
    g_calibrate = 1;
    if (b16) {
        KV gt4[] = {{"IOSurfaceAllocSize", 4 << 20}};
        run_both_kv("b16 plane 1152 + TOP alloc 4 MiB", b16, 0, 1, gt4, 0, NULL);
        KV gp1[] = {{"IOSurfacePlaneOffset", 0x100000}};
        run_both_kv("b16 plane 1152 + TOP alloc 4 MiB + offset 0x100000", b16, 0, 1, gt4, 1, gp1);
        KV gt16k[] = {{"IOSurfaceAllocSize", 16384}};
        run_both_kv("b16 plane 1152 + TOP alloc 16384", b16, 0, 1, gt16k, 0, NULL);
        KV gt64k[] = {{"IOSurfaceAllocSize", 65536}};
        run_both_kv("b16 plane 1152 + TOP alloc 65536", b16, 0, 1, gt64k, 0, NULL);
        KV gpb[] = {{"IOSurfacePlaneBytesPerRow", 65536}};
        run_both_kv("b16 plane 1152 + TOP alloc 4 MiB + bpr 65536", b16, 0, 1, gt4, 1, gpb);
    }
    {
        KV gt4[] = {{"IOSurfaceAllocSize", 4 << 20}};
        run_both_kv("b64 plane 4224 + TOP alloc 4 MiB", b64, 0, 1, gt4, 0, NULL);
        KV gp1[] = {{"IOSurfacePlaneOffset", 0x100000}};
        run_both_kv("b64 plane 4224 + TOP alloc 4 MiB + offset 0x100000", b64, 0, 1, gt4, 1, gp1);
        KV gt64k[] = {{"IOSurfaceAllocSize", 65536}};
        KV gps[] = {{"IOSurfacePlaneSize", 8192}};
        run_both_kv("b64 planeSize 8192 + TOP alloc 65536", b64, 0, 1, gt64k, 1, gps);
    }
    g_calibrate = 0;

    // ---------------------------------------------------------------- H
    printf("\n== H. planeBase vs planeOffset (which field moves the plane base) ==\n");
    {
        KV h1[] = {{"IOSurfacePlaneOffset", 0x100000}, {"IOSurfacePlaneBase", 0}};
        run_plane_kv("b64 offset=0x100000 base=0", b64, 0, 2, h1);
        KV h2[] = {{"IOSurfacePlaneOffset", 0}, {"IOSurfacePlaneBase", 0x100000}};
        run_plane_kv("b64 offset=0 base=0x100000", b64, 0, 2, h2);
        KV h3[] = {{"IOSurfacePlaneOffset", 0x100000}, {"IOSurfacePlaneBase", 0x100000}};
        run_plane_kv("b64 offset=0x100000 base=0x100000", b64, 0, 2, h3);
        KV h4[] = {{"IOSurfacePlaneOffset", 0x200000}, {"IOSurfacePlaneBase", 0x100000}};
        run_plane_kv("b64 offset=0x200000 base=0x100000", b64, 0, 2, h4);
    }

    // ---------------------------------------------------------------- I
    printf("\n== I. multi-plane bound rule (alloc 3776; plane1 size 1152) ==\n");
    {
        CFMutableDictionaryRef b2 = cv_baseline(64, 16, '&8v0');
        if (b2) {
            KV i1a[] = {{"IOSurfacePlaneOffset", 0x100000}, {"IOSurfacePlaneBase", 0x100000}};
            KV i1b[] = {{"IOSurfacePlaneOffset", 0x100000}, {"IOSurfacePlaneBase", 0x100000}};
            {
                CFMutableDictionaryRef d = deepcopy(b2);
                apply_kv(plane_at(d, 0), 1, i1a);
                apply_kv(plane_at(d, 1), 1, i1b);
                finish("plane0 off=0x100000, plane1 off=0x100000 (both)", d);
            }
            {
                CFMutableDictionaryRef d = deepcopy(b2);
                KV a[] = {{"IOSurfacePlaneOffset", 0x100000}};
                KV b[] = {{"IOSurfacePlaneOffset", 0}};
                apply_kv(plane_at(d, 0), 1, a);
                apply_kv(plane_at(d, 1), 1, b);
                finish("plane0 off=0x100000, plane1 off=0 (below plane0)", d);
            }
            {
                CFMutableDictionaryRef d = deepcopy(b2);
                KV a[] = {{"IOSurfacePlaneOffset", 0x1000}};
                apply_kv(plane_at(d, 0), 1, a);
                apply_kv(plane_at(d, 1), 1, a);
                finish("plane0 off=0x1000, plane1 off=0x1000", d);
            }
            {
                CFMutableDictionaryRef d = deepcopy(b2);
                KV a[] = {{"IOSurfacePlaneOffset", 2624}}; // alloc 3776 - plane1 size 1152
                apply_kv(plane_at(d, 1), 1, a);
                finish("plane1 off=2624 (= alloc - 1152, exact)", d);
            }
            {
                CFMutableDictionaryRef d = deepcopy(b2);
                KV a[] = {{"IOSurfacePlaneOffset", 2625}};
                apply_kv(plane_at(d, 1), 1, a);
                finish("plane1 off=2625 (one over)", d);
            }
            {
                CFMutableDictionaryRef d = deepcopy(b2);
                KV a0[] = {{"IOSurfacePlaneOffset", 0x1000}};
                KV a1[] = {{"IOSurfacePlaneOffset", 0x2000}};
                apply_kv(plane_at(d, 0), 1, a0);
                apply_kv(plane_at(d, 1), 1, a1);
                finish("plane0 off=0x1000, plane1 off=0x2000 (span 0x1000+3712)", d);
            }
            {
                CFMutableDictionaryRef d = deepcopy(b2);
                KV a0[] = {{"IOSurfacePlaneOffset", 0x100000}};
                KV a1[] = {{"IOSurfacePlaneOffset", 0x100000 + 2624}};
                apply_kv(plane_at(d, 0), 1, a0);
                apply_kv(plane_at(d, 1), 1, a1);
                finish("plane0 off=0x100000, plane1 off=+2624 (span 3776 exact)", d);
            }
            CFRelease(b2);
        }
    }

    // ---------------------------------------------------------------- J
    printf("\n== J. IOSurfacePlaneBase sweep (offset left 0) ==\n");
    {
        long long bs[] = {0, 128, 4096, 4224, 4288, 0x10000, 0x100000};
        for (unsigned i = 0; i < sizeof(bs)/sizeof(bs[0]); i++) {
            char nm[128];
            snprintf(nm, sizeof nm, "b64 planeBase = 0x%llx", bs[i]);
            KV kv[] = {{"IOSurfacePlaneBase", bs[i]}};
            run_plane_kv(nm, b64, 0, 1, kv);
        }
        KV j1[] = {{"IOSurfacePlaneBase", 0x1000}, {"IOSurfacePlaneOffset", 0x1000}};
        run_plane_kv("b64 planeBase = 0x1000 + offset 0x1000", b64, 0, 2, j1);
        KV j2[] = {{"IOSurfacePlaneBase", 0x2000}, {"IOSurfacePlaneOffset", 0x1000}};
        run_plane_kv("b64 planeBase = 0x2000 + offset 0x1000", b64, 0, 2, j2);
    }

    // ---------------------------------------------------------------- K
    printf("\n== K. multi-plane: offset-only vs base-only mutations (alloc 3776) ==\n");
    {
        CFMutableDictionaryRef b2 = cv_baseline(64, 16, '&8v0');
        if (b2) {
            print_plane_summary("b8v0", b2, 0);
            print_plane_summary("b8v0", b2, 1);
            long long offs[] = {0, 0x1000, 4096, 8192, 0x100000};
            for (unsigned i = 0; i < sizeof(offs)/sizeof(offs[0]); i++) {
                char nm[128];
                snprintf(nm, sizeof nm, "plane1 OFFSET only = 0x%llx (base stays 2560)", offs[i]);
                KV kv[] = {{"IOSurfacePlaneOffset", offs[i]}};
                run_plane_kv(nm, b2, 1, 1, kv);
            }
            long long bases[] = {0, 0x1000, 4096, 8192, 0x100000};
            for (unsigned i = 0; i < sizeof(bases)/sizeof(bases[0]); i++) {
                char nm[128];
                snprintf(nm, sizeof nm, "plane1 BASE only = 0x%llx (offset stays 2560)", bases[i]);
                KV kv[] = {{"IOSurfacePlaneBase", bases[i]}};
                run_plane_kv(nm, b2, 1, 1, kv);
            }
            {
                CFMutableDictionaryRef d = deepcopy(b2);
                KV a0[] = {{"IOSurfacePlaneOffset", 0x100000}};
                KV a1[] = {{"IOSurfacePlaneOffset", 0x100000}};
                apply_kv(plane_at(d, 0), 1, a0);
                apply_kv(plane_at(d, 1), 1, a1);
                finish("plane0 OFFSET=0x100000, plane1 OFFSET=0x100000 (bases untouched)", d);
            }
            CFRelease(b2);
        }
    }

    if (b16) CFRelease(b16);
    CFRelease(b64);
    printf("\ndone.\n");
    return 0;
}
