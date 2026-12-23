// SPDX-License-Identifier: GPL-3.0-or-later
/* liberoxs: the Windows screen in a Mac window.
 *
 * kstart (kscreen.c) starts this program with a shared memory object that
 * holds the screen (32-bit pixels: blue, green, red, unused; rows top to
 * bottom), a count of its changes after them, and one end of a socket. The window
 * looks at the count about 60 times a second. When kstart ends, the socket closes and
 * the window goes; closing the window ends kstart (it sees the socket close).
 * The window can be resized, and fill the screen (its green button, or Ctrl-Cmd-F):
 * the picture is scaled, Windows' own size stays.
 *
 *   lxview <memory fd> <width> <height> <socket fd> <pixels in a point> [full]
 *   lxview size [full]    prints the room for a window's content, or the whole screen, in points, and its pixels in a point
 */
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#include <sys/mman.h>
#include <math.h>

static const uint8_t *pixels;
static size_t width, height;
static double density = 1;	/* Windows' pixels for each point */
static const uint32_t *changes;
static int sock = -1;

typedef struct { uint16_t kind, flags, code, buttons; int32_t x, y; int16_t wheel; uint16_t reserved; } input_event;

static void send_event(input_event e)
{
	if (write(sock, &e, sizeof e) != sizeof e) { /* kstart is gone; the socket watcher ends us */ }
}

/* Mac key code -> PC set 1 scan code; 0xE0xx: extended; 0: none */
static const uint16_t scan[128] = {
	[0x00]=0x1E,[0x01]=0x1F,[0x02]=0x20,[0x03]=0x21,[0x04]=0x23,[0x05]=0x22,[0x06]=0x2C,[0x07]=0x2D,
	[0x08]=0x2E,[0x09]=0x2F,[0x0A]=0x56,[0x0B]=0x30,[0x0C]=0x10,[0x0D]=0x11,[0x0E]=0x12,[0x0F]=0x13,
	[0x10]=0x15,[0x11]=0x14,[0x12]=0x02,[0x13]=0x03,[0x14]=0x04,[0x15]=0x05,[0x16]=0x07,[0x17]=0x06,
	[0x18]=0x0D,[0x19]=0x0A,[0x1A]=0x08,[0x1B]=0x0C,[0x1C]=0x09,[0x1D]=0x0B,[0x1E]=0x1B,[0x1F]=0x18,
	[0x20]=0x16,[0x21]=0x1A,[0x22]=0x17,[0x23]=0x19,[0x24]=0x1C,[0x25]=0x26,[0x26]=0x24,[0x27]=0x28,
	[0x28]=0x25,[0x29]=0x27,[0x2A]=0x2B,[0x2B]=0x33,[0x2C]=0x35,[0x2D]=0x31,[0x2E]=0x32,[0x2F]=0x34,
	[0x30]=0x0F,[0x31]=0x39,[0x32]=0x29,[0x33]=0x0E,[0x35]=0x01,[0x36]=0xE01D,[0x37]=0x1D,[0x38]=0x2A,
	[0x39]=0x3A,[0x3A]=0x38,[0x3B]=0x1D,[0x3C]=0x36,[0x3D]=0xE038,[0x3E]=0xE01D,
	[0x41]=0x53,[0x43]=0x37,[0x45]=0x4E,[0x47]=0x45,[0x4B]=0xE035,[0x4C]=0xE01C,[0x4E]=0x4A,
	[0x52]=0x52,[0x53]=0x4F,[0x54]=0x50,[0x55]=0x51,[0x56]=0x4B,[0x57]=0x4C,[0x58]=0x4D,[0x59]=0x47,
	[0x5B]=0x48,[0x5C]=0x49,[0x60]=0x3F,[0x61]=0x40,[0x62]=0x41,[0x63]=0x3D,[0x64]=0x42,[0x65]=0x43,
	[0x67]=0x57,[0x6D]=0x44,[0x6F]=0x58,[0x72]=0xE052,[0x73]=0xE047,[0x74]=0xE049,[0x75]=0xE053,
	[0x76]=0x3E,[0x77]=0xE04F,[0x78]=0x3C,[0x79]=0xE051,[0x7A]=0x3B,[0x7B]=0xE04B,[0x7C]=0xE04D,
	[0x7D]=0xE050,[0x7E]=0xE048,
};

static uint8_t held[128];	/* the keys Windows has as down */

static void send_key(unsigned short mac, int down)
{
	uint16_t s = mac < 128 ? scan[mac] : 0;
	if (!s) return;
	held[mac] = down;
	input_event e = { .kind = 1, .code = s & 0xFF, .flags = (down ? 0 : 1) | ((s >> 8) == 0xE0 ? 2 : 0) };
	send_event(e);
}

/* the Mac tells only the active app of a key let go: with Cmd-Tab, Windows would keep Ctrl down */
static void release_keys(void)
{
	for (unsigned short k = 0; k < 128; k++) if (held[k]) send_key(k, 0);
}

@interface ScreenView : NSView
- (void)sharpness;
@end

@implementation ScreenView
- (BOOL)wantsUpdateLayer { return YES; }
- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent *)event { (void)event; return YES; }

- (void)keyDown:(NSEvent *)event { send_key(event.keyCode, 1); }
- (void)keyUp:(NSEvent *)event { send_key(event.keyCode, 0); }
- (BOOL)performKeyEquivalent:(NSEvent *)event
{
	if (event.keyCode == 0x03 && (event.modifierFlags & (NSEventModifierFlagCommand | NSEventModifierFlagControl)) ==
	    (NSEventModifierFlagCommand | NSEventModifierFlagControl)) {
		if (event.type == NSEventTypeKeyDown && !event.isARepeat) { release_keys(); [self.window toggleFullScreen:nil]; }
		return YES;
	}
	/* Command shortcuts go to Windows too (as Ctrl), not to this app */
	if (event.type == NSEventTypeKeyDown) { send_key(event.keyCode, 1); return YES; }
	return NO;
}
- (void)flagsChanged:(NSEvent *)event
{
	unsigned short k = event.keyCode;
	if (k >= 128) return;
	if (k == 0x39) { send_key(k, 1); send_key(k, 0); return; }	/* Caps Lock: one press per change */
	/* a key let go while another app had the keyboard: its next event is a press again */
	static const NSEventModifierFlags flag[128] = { [0x36] = NSEventModifierFlagCommand, [0x37] = NSEventModifierFlagCommand,
		[0x38] = NSEventModifierFlagShift, [0x3C] = NSEventModifierFlagShift, [0x3A] = NSEventModifierFlagOption,
		[0x3D] = NSEventModifierFlagOption, [0x3B] = NSEventModifierFlagControl, [0x3E] = NSEventModifierFlagControl };
	int down = !held[k] && (!flag[k] || (event.modifierFlags & flag[k]));
	if (down || held[k]) send_key(k, down);
}

/* where the picture is in the view: all of it, or with bars when the shape differs (full screen) */
- (NSRect)picture
{
	NSSize v = self.bounds.size;
	double s = MIN(v.width / width, v.height / height), w = width * s, h = height * s;
	return NSMakeRect((v.width - w) / 2, (v.height - h) / 2, w, h);
}
- (void)place:(NSEvent *)event into:(input_event *)e
{
	NSPoint p = [self convertPoint:event.locationInWindow fromView:nil];
	NSRect r = self.picture;
	double fx = (p.x - r.origin.x) / r.size.width, fy = (p.y - r.origin.y) / r.size.height;
	e->x = (int32_t)(MAX(0, MIN(1, fx)) * 65535);
	e->y = (int32_t)(MAX(0, MIN(1, fy)) * 65535);
}
/* a whole number of the Mac's pixels for each of Windows': sharp; anything else is smoothed */
- (void)sharpness
{
	double s = self.picture.size.width * self.window.backingScaleFactor / width;
	self.layer.magnificationFilter = fabs(s - round(s)) < 0.001 ? kCAFilterNearest : kCAFilterLinear;
}
- (void)setFrameSize:(NSSize)size { [super setFrameSize:size]; [self sharpness]; }
- (void)viewDidChangeBackingProperties { [super viewDidChangeBackingProperties]; [self sharpness]; }

- (void)mouse:(NSEvent *)event buttons:(uint16_t)buttons
{
	input_event e = { .kind = 2, .flags = 1 /* MOUSE_MOVE_ABSOLUTE */, .buttons = buttons };
	[self place:event into:&e];
	send_event(e);
}
- (void)mouseMoved:(NSEvent *)e { [self mouse:e buttons:0]; }
- (void)mouseDragged:(NSEvent *)e { [self mouse:e buttons:0]; }
- (void)rightMouseDragged:(NSEvent *)e { [self mouse:e buttons:0]; }
- (void)otherMouseDragged:(NSEvent *)e { [self mouse:e buttons:0]; }
- (void)mouseDown:(NSEvent *)e { [self mouse:e buttons:0x0001]; }
- (void)mouseUp:(NSEvent *)e { [self mouse:e buttons:0x0002]; }
- (void)rightMouseDown:(NSEvent *)e { [self mouse:e buttons:0x0004]; }
- (void)rightMouseUp:(NSEvent *)e { [self mouse:e buttons:0x0008]; }
- (void)otherMouseDown:(NSEvent *)e { [self mouse:e buttons:0x0010]; }
- (void)otherMouseUp:(NSEvent *)e { [self mouse:e buttons:0x0020]; }
- (void)scrollWheel:(NSEvent *)event
{
	static double pending;
	pending += event.hasPreciseScrollingDeltas ? event.scrollingDeltaY * 4 : event.scrollingDeltaY * 120;
	int steps = (int)pending;
	if (!steps) return;
	pending -= steps;
	input_event e = { .kind = 2, .flags = 1, .buttons = 0x0400 /* MOUSE_WHEEL */, .wheel = (int16_t)steps };
	[self place:event into:&e];
	send_event(e);
}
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

#define STYLE (NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable)
static int full;

/* the largest content of a window on the Mac's screen, beside the menu bar and the Dock */
static NSSize room(void)
{
	NSScreen *s = NSScreen.mainScreen;
	return full ? s.frame.size : [NSWindow contentRectForFrameRect:s.visibleFrame styleMask:STYLE].size;
}

@implementation Viewer
- (void)applicationDidFinishLaunching:(NSNotification *)note
{
	NSSize most = [NSWindow contentRectForFrameRect:NSScreen.mainScreen.visibleFrame styleMask:STYLE].size;
	double fit = MIN(1, MIN(most.width / (width / density), most.height / (height / density)));
	NSRect frame = NSMakeRect(0, 0, floor(width / density * fit), floor(height / density * fit));
	self.window = [[NSWindow alloc] initWithContentRect:frame
		styleMask:STYLE
		backing:NSBackingStoreBuffered defer:NO];
	self.window.title = @"liberoxs";
	self.window.delegate = self;
	self.window.contentAspectRatio = NSMakeSize(width, height);
	self.window.contentMinSize = NSMakeSize(width / density / 4, height / density / 4);
	self.window.collectionBehavior = NSWindowCollectionBehaviorFullScreenPrimary;
	self.view = [[ScreenView alloc] initWithFrame:frame];
	self.view.wantsLayer = YES;
	self.view.layer.contentsGravity = kCAGravityResizeAspect;
	self.view.layer.backgroundColor = NSColor.blackColor.CGColor;
	self.window.contentView = self.view;
	[self.view sharpness];
	self.window.acceptsMouseMovedEvents = YES;
	[self.window makeFirstResponder:self.view];
	[self.window center];
	[self.window makeKeyAndOrderFront:nil];
	[NSApp activateIgnoringOtherApps:YES];
	if (full) [self.window toggleFullScreen:nil];

	[NSTimer scheduledTimerWithTimeInterval:1.0 / 60 repeats:YES block:^(NSTimer *t) {
		(void)t;
		static uint32_t shown;
		uint32_t now = __atomic_load_n(changes, __ATOMIC_ACQUIRE);
		if (now != shown) { shown = now; self.view.needsDisplay = YES; }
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
- (void)windowDidResignKey:(NSNotification *)note { (void)note; release_keys(); }
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)app { (void)app; return YES; }
@end

int main(int argc, char **argv)
{
	full = !strcmp(argv[argc - 1], "full");
	if (argc > 1 && !strcmp(argv[1], "size")) {
		@autoreleasepool { NSSize s = room(); printf("%d %d %d\n", (int)s.width, (int)s.height, (int)round(NSScreen.mainScreen.backingScaleFactor)); }
		return 0;
	}
	if (argc != 6 + full) {
		fprintf(stderr, "usage: lxview <memory fd> <width> <height> <socket fd> <pixels in a point> [full]\n");
		return 2;
	}
	int fd = atoi(argv[1]);
	width = strtoul(argv[2], NULL, 10);
	height = strtoul(argv[3], NULL, 10);
	sock = atoi(argv[4]);
	density = MAX(1, atof(argv[5]));
	pixels = mmap(NULL, width * height * 4 + 4, PROT_READ, MAP_SHARED, fd, 0);
	if (pixels == MAP_FAILED || !width || !height) {
		perror("lxview: the screen memory");
		return 1;
	}
	changes = (const uint32_t *)(const void *)(pixels + width * height * 4);
	@autoreleasepool {
		NSApplication *app = [NSApplication sharedApplication];
		app.activationPolicy = NSApplicationActivationPolicyRegular;
		Viewer *viewer = [Viewer new];
		app.delegate = viewer;
		[app run];
	}
	return 0;
}
