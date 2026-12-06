/*
 * vkcube_host — nib-free macOS host for the Khronos Vulkan-Tools cube.c.  SPDX-License-Identifier: MIT
 *
 * The official vkcube.app needs ibtool (full Xcode) for its storyboard.  This host
 * does what its DemoViewController does — a layer-backed view with a CAMetalLayer,
 * demo_main(), demo_run() from a CVDisplayLink — without a nib, and links the real
 * Vulkan loader, so the GPU is found through the installed ICD like any app.
 *
 * Usage: vkcube_host [cube.c options, e.g. --c 600 --gpu_number 0]
 * Test hooks (environment):
 *   VKCUBE_RESIZE=1    resize the window at 1/3 and 2/3 of --c frames (swapchain recreation)
 *   VKCUBE_CAPTURE=f   on exit read the window back, write f (PNG) and check it is not blank
 */
#import <Cocoa/Cocoa.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CVDisplayLink.h>
#import <ImageIO/ImageIO.h>
#include <dlfcn.h>

#include "cube.c"

static struct demo g_demo;
static CVDisplayLinkRef g_link;
static NSWindow *g_win;
static int g_exit = 0;
static int g_resizes = 0;

@interface CubeView : NSView
@end
@implementation CubeView
- (BOOL)wantsUpdateLayer { return YES; }
- (CALayer *)makeBackingLayer {
   CAMetalLayer *layer = [CAMetalLayer layer];
   CGSize s = [self convertSizeToBacking:CGSizeMake(1.0, 1.0)];
   layer.contentsScale = MIN(s.width, s.height);
   return layer;
}
@end

static CVReturn
display_link_cb(CVDisplayLinkRef link, const CVTimeStamp *now, const CVTimeStamp *out,
                CVOptionFlags in, CVOptionFlags *flags, void *target)
{
   struct demo *demo = target;
   demo_run(demo);
   if (demo->quit) CVDisplayLinkStop(link);
   return kCVReturnSuccess;
}

/* Read back our own window (allowed without Screen Recording permission). */
static int
capture_window(const char *path)
{
   typedef CGImageRef (*PFN_cgwlci)(CGRect, uint32_t, uint32_t, uint32_t);
   PFN_cgwlci cgwlci = (PFN_cgwlci)dlsym(RTLD_DEFAULT, "CGWindowListCreateImage");
   CGImageRef cap = cgwlci ? cgwlci(CGRectNull, 1u << 3, (uint32_t)[g_win windowNumber], 1u << 0) : NULL;
   if (!cap) { printf("SKIP capture   window image unavailable\n"); return 0; }
   const size_t w = CGImageGetWidth(cap), h = CGImageGetHeight(cap);
   uint8_t *px = calloc(w * h, 4);
   CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
   CGContextRef ctx = CGBitmapContextCreate(px, w, h, 8, w * 4, cs,
                                            kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
   CGContextDrawImage(ctx, CGRectMake(0, 0, w, h), cap);
   /* the cube (textured, lit) covers the centre; the clear colour is a flat grey */
   int lit = 0, n = 0;
   uint32_t hist[64] = { 0 };
   for (size_t y = h / 4; y < 3 * h / 4; y += 4)
      for (size_t x = w / 4; x < 3 * w / 4; x += 4, n++) {
         const uint8_t *p = px + 4 * (y * w + x);
         hist[(p[0] >> 6) << 4 | (p[1] >> 6) << 2 | (p[2] >> 6)]++;
         if (abs((int)p[0] - (int)p[1]) > 24 || abs((int)p[1] - (int)p[2]) > 24 || p[0] > 120) lit++;
      }
   int colours = 0;
   for (int i = 0; i < 64; i++) colours += hist[i] > (uint32_t)n / 200;
   const int ok = lit > n / 10 && colours >= 4;
   printf("%s capture   %zux%zu window, centre samples %d: non-background %d, colour bins %d\n",
          ok ? "PASS" : "FAIL", w, h, n, lit, colours);
   CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
   CGImageDestinationRef d = CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL);
   if (d) { CGImageDestinationAddImage(d, cap, NULL); CGImageDestinationFinalize(d); CFRelease(d); }
   CFRelease(url);
   CGContextRelease(ctx); CGColorSpaceRelease(cs); free(px); CGImageRelease(cap);
   return ok ? 0 : 1;
}

@interface Ticker : NSObject
@end
@implementation Ticker
- (void)tick:(NSTimer *)t {
   const int32_t fc = g_demo.frameCount;
   if (getenv("VKCUBE_RESIZE") && fc != INT32_MAX) {
      if (g_resizes == 0 && g_demo.curFrame >= fc / 3) {
         [g_win setContentSize:NSMakeSize(800, 450)]; g_resizes++;
         printf("  resize -> 800x450 at frame %d\n", g_demo.curFrame);
      } else if (g_resizes == 1 && g_demo.curFrame >= 2 * fc / 3) {
         [g_win setContentSize:NSMakeSize(500, 500)]; g_resizes++;
         printf("  resize -> 500x500 at frame %d\n", g_demo.curFrame);
      }
      fflush(stdout);
   }
   if (g_demo.quit || ![g_win isVisible]) {
      [t invalidate];
      CVDisplayLinkStop(g_link);
      printf("frames %d, swapchain %ux%u\n", g_demo.curFrame, g_demo.width, g_demo.height);
      const char *cap = getenv("VKCUBE_CAPTURE");
      if (cap) g_exit |= capture_window(cap);
      if (getenv("VKCUBE_RESIZE") && g_resizes != 2) { printf("FAIL resize   %d/2 resizes\n", g_resizes); g_exit |= 1; }
      [NSApp stop:nil];
      [NSApp postEvent:[NSEvent otherEventWithType:NSEventTypeApplicationDefined location:NSZeroPoint
                                     modifierFlags:0 timestamp:0 windowNumber:0 context:nil
                                           subtype:0 data1:0 data2:0] atStart:YES];
   }
}
@end

int
main(int argc, const char *argv[])
{
   @autoreleasepool {
      [NSApplication sharedApplication];
      [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
      g_win = [[NSWindow alloc] initWithContentRect:NSMakeRect(240, 240, 500, 500)
                                          styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                    NSWindowStyleMaskResizable | NSWindowStyleMaskMiniaturizable
                                            backing:NSBackingStoreBuffered defer:NO];
      [g_win setTitle:@"vkcube (Vulkan-Tools) — system Vulkan loader + ICD"];
      [g_win setReleasedWhenClosed:NO];
      CubeView *view = [[CubeView alloc] initWithFrame:NSMakeRect(0, 0, 500, 500)];
      view.wantsLayer = YES;
      [g_win setContentView:view];
      [g_win makeKeyAndOrderFront:nil];
      [NSApp finishLaunching];
      [NSApp activateIgnoringOtherApps:YES];

      demo_main(&g_demo, (__bridge void *)view.layer, argc, argv);
      if (!g_demo.initialized) { printf("FAIL demo_main\n"); return 1; }

      Ticker *ticker = [Ticker new];
      [NSTimer scheduledTimerWithTimeInterval:0.05 target:ticker selector:@selector(tick:) userInfo:nil repeats:YES];
      CVDisplayLinkCreateWithActiveCGDisplays(&g_link);
      CVDisplayLinkSetOutputCallback(g_link, &display_link_cb, &g_demo);
      CVDisplayLinkStart(g_link);
      [NSApp run];

      /* the display-link thread may still be inside demo_run: wait for it */
      while (CVDisplayLinkIsRunning(g_link)) usleep(1000);
      usleep(50000);
      vkDeviceWaitIdle(g_demo.device);
      CVDisplayLinkRelease(g_link);
      demo_cleanup(&g_demo);
      [g_win close];
      printf("summary: %s\n", g_exit ? "FAILED" : "PASSED");
      return g_exit;
   }
}
