// m2s_probe - create compressed surfaces via CoreVideo on macOS and dump the plane layout.
// Pure userspace, own machine, no hardware MSR access. Private IOSurface accessors via dlsym.
#include <CoreFoundation/CoreFoundation.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurface.h>
#include <dlfcn.h>
#include <stdio.h>

typedef size_t (*sz_plane_fn)(IOSurfaceRef, size_t);
typedef unsigned (*u32_plane_fn)(IOSurfaceRef, size_t);

static void *g_ios;

static sz_plane_fn get_sz(const char *name) { return (sz_plane_fn)dlsym(g_ios, name); }
static u32_plane_fn get_u32(const char *name) { return (u32_plane_fn)dlsym(g_ios, name); }

static void dump_surface(IOSurfaceRef s, const char *tag, int w, int h, OSType fmt) {
    printf("\n=== %s  fmt='%c%c%c%c' (%u) %dx%d ===\n", tag,
           (char)(fmt >> 24), (char)(fmt >> 16), (char)(fmt >> 8), (char)fmt, (unsigned)fmt, w, h);
    if (!s) { printf("  surface = NULL\n"); return; }
    size_t planes = IOSurfaceGetPlaneCount(s);
    printf("  planeCount = %zu   width=%zu height=%zu bpr=%zu allocSize=%zu\n",
           planes, IOSurfaceGetWidth(s), IOSurfaceGetHeight(s),
           IOSurfaceGetBytesPerRow(s), IOSurfaceGetAllocSize(s));

    sz_plane_fn f_size   = get_sz("IOSurfaceGetSizeOfPlane");
    sz_plane_fn f_tw     = get_sz("IOSurfaceGetTileWidthOfPlane");
    sz_plane_fn f_th     = get_sz("IOSurfaceGetTileHeightOfPlane");
    sz_plane_fn f_bptd   = get_sz("IOSurfaceGetBytesPerTileDataOfPlane");
    sz_plane_fn f_wtiles = get_sz("IOSurfaceGetWidthInCompressedTilesOfPlane");
    sz_plane_fn f_htiles = get_sz("IOSurfaceGetHeightInCompressedTilesOfPlane");
    u32_plane_fn f_ct    = get_u32("IOSurfaceGetCompressionTypeOfPlane");
    u32_plane_fn f_af    = get_u32("IOSurfaceGetAddressFormatOfPlane");

    for (size_t p = 0; p < planes; p++) {
        printf("  plane %zu: w=%zu h=%zu bpr=%zu bpe=%zu", p,
               IOSurfaceGetWidthOfPlane(s, p), IOSurfaceGetHeightOfPlane(s, p),
               IOSurfaceGetBytesPerRowOfPlane(s, p),
               IOSurfaceGetBytesPerElementOfPlane(s, p));
        if (f_size)   printf(" size=%zu", (size_t)f_size(s, p));
        if (f_tw)     printf(" tileW=%zu", (size_t)f_tw(s, p));
        if (f_th)     printf(" tileH=%zu", (size_t)f_th(s, p));
        if (f_bptd)   printf(" bptd=%zu", (size_t)f_bptd(s, p));
        if (f_wtiles) printf(" wTiles=%zu", (size_t)f_wtiles(s, p));
        if (f_htiles) printf(" hTiles=%zu", (size_t)f_htiles(s, p));
        if (f_ct)     printf(" compType=%u", f_ct(s, p));
        if (f_af)     printf(" addrFmt=%u", f_af(s, p));
        printf("\n");
    }

    CFMutableDictionaryRef all = IOSurfaceCopyAllValues(s);
    if (all) {
        CFStringRef desc = CFCopyDescription(all);
        if (desc) {
            char *buf = NULL; CFIndex n = CFStringGetMaximumSizeForEncoding(CFStringGetLength(desc), kCFStringEncodingUTF8) + 1;
            buf = malloc(n);
            if (buf && CFStringGetCString(desc, buf, n, kCFStringEncodingUTF8)) printf("  props: %s\n", buf);
            free(buf);
            CFRelease(desc);
        }
        CFRelease(all);
    }
}

static IOSurfaceRef make_cv(size_t w, size_t h, OSType fmt) {
    CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFMutableDictionaryRef ioProps = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(attrs, kCVPixelBufferIOSurfacePropertiesKey, ioProps);
    CFRelease(ioProps);
    CVPixelBufferRef pb = NULL;
    CVReturn err = CVPixelBufferCreate(kCFAllocatorDefault, w, h, fmt, attrs, &pb);
    printf("CVPixelBufferCreate(%dx%zu, '%c%c%c%c') -> %d\n", (int)w, h,
           (char)(fmt >> 24), (char)(fmt >> 16), (char)(fmt >> 8), (char)fmt, err);
    CFRelease(attrs);
    if (err || !pb) return NULL;
    IOSurfaceRef s = CVPixelBufferGetIOSurface(pb);
    if (s) CFRetain(s);
    CFRelease(pb);
    return s;
}

int main(void) {
    g_ios = dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface", RTLD_NOW);
    struct { OSType fmt; const char *name; size_t w, h; } cases[] = {
        { '420v', "420v (uncompressed ref)", 64, 16 },
        { 'BGRA', "BGRA (uncompressed ref)", 64, 16 },
        { '&BGA', "lossless 32BGRA", 64, 16 },
        { '&8v0', "lossless 420v 8-bit", 64, 16 },
        { '&xv0', "lossless 420v 10-bit", 64, 16 },
        { '&BGA', "lossless 32BGRA narrow", 16, 16 },
        { '&8v0', "lossless 420v narrow", 16, 16 },
        { '-8v0', "lossy 420v 8-bit", 64, 16 },
    };
    for (unsigned i = 0; i < sizeof(cases)/sizeof(cases[0]); i++) {
        IOSurfaceRef s = make_cv(cases[i].w, cases[i].h, cases[i].fmt);
        dump_surface(s, cases[i].name, (int)cases[i].w, (int)cases[i].h, cases[i].fmt);
        if (s) CFRelease(s);
    }
    return 0;
}
