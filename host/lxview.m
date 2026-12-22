// SPDX-License-Identifier: GPL-3.0-or-later
/* liberoxs: the Windows screen in a Mac window.
 *
 * kstart (kscreen.c) starts this program with a shared memory object that
 * holds the screen (32-bit pixels: blue, green, red, unused; rows top to
 * bottom) and one end of a socket. The window shows the memory about 60
 * times a second. When kstart ends, the socket closes and the window goes;
 * closing the window ends kstart (it sees the socket close).
 *
 *   lxview <memory fd> <width> <height> <socket fd>
 */
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#include <sys/mman.h>

static const uint8_t *pixels;
static size_t width, height;
static int sock = -1;

@interface ScreenView : NSView
@end

@implementation ScreenView
- (BOOL)wantsUpdateLayer { return YES; }
- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
- (void)updateLayer
{
	static CGColorSpaceRef space;
	if (!space) space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
	CFDataRef data = CFDataCreate(NULL, pixels, width * height * 4);	/* a copy: the screen keeps changing */
	CGDataProviderRef provider = CGDataProviderCreateWithCFData(data);
	CGImageRef image = CGImageCreate(width, height, 8, 32, width * 4, space,
		kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst, provider, NULL, false, kCGRenderingIntentDefault);
	self.layer.contents = (__bridge id)image;
	CGImageRelease(image);
	CGDataProviderRelease(provider);
	CFRelease(data);
}
@end

@interface Viewer : NSObject <NSApplicationDelegate, NSWindowDelegate>
@property (strong) NSWindow *window;
@property (strong) ScreenView *view;
@property (strong) dispatch_source_t gone;
@end

@implementation Viewer
- (void)applicationDidFinishLaunching:(NSNotification *)note
{
	NSRect frame = NSMakeRect(0, 0, width, height);
	self.window = [[NSWindow alloc] initWithContentRect:frame
		styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable
		backing:NSBackingStoreBuffered defer:NO];
	self.window.title = @"liberoxs";
	self.window.delegate = self;
	self.view = [[ScreenView alloc] initWithFrame:frame];
	self.view.wantsLayer = YES;
	self.view.layer.magnificationFilter = kCAFilterNearest;
	self.window.contentView = self.view;
	[self.window center];
	[self.window makeKeyAndOrderFront:nil];
	[NSApp activateIgnoringOtherApps:YES];

	[NSTimer scheduledTimerWithTimeInterval:1.0 / 60 repeats:YES block:^(NSTimer *t) {
		(void)t;
		self.view.needsDisplay = YES;
	}];

	/* kstart has ended when its end of the socket closes */
	dispatch_source_t gone = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, sock, 0, dispatch_get_main_queue());
	dispatch_source_set_event_handler(gone, ^{
		char b[256];
		if (read(sock, b, sizeof b) <= 0) [NSApp terminate:nil];
	});
	dispatch_resume(gone);
	self.gone = gone;	/* kept while the app runs */
}
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)app { (void)app; return YES; }
@end

int main(int argc, char **argv)
{
	if (argc != 5) {
		fprintf(stderr, "usage: lxview <memory fd> <width> <height> <socket fd>\n");
		return 2;
	}
	int fd = atoi(argv[1]);
	width = strtoul(argv[2], NULL, 10);
	height = strtoul(argv[3], NULL, 10);
	sock = atoi(argv[4]);
	pixels = mmap(NULL, width * height * 4, PROT_READ, MAP_SHARED, fd, 0);
	if (pixels == MAP_FAILED || !width || !height) {
		perror("lxview: the screen memory");
		return 1;
	}
	@autoreleasepool {
		NSApplication *app = [NSApplication sharedApplication];
		app.activationPolicy = NSApplicationActivationPolicyRegular;
		Viewer *viewer = [Viewer new];
		app.delegate = viewer;
		[app run];
	}
	return 0;
}
