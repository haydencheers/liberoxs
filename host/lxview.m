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

static void send_key(unsigned short mac, int down)
{
	uint16_t s = mac < 128 ? scan[mac] : 0;
	if (!s) return;
	input_event e = { .kind = 1, .code = s & 0xFF, .flags = (down ? 0 : 1) | ((s >> 8) == 0xE0 ? 2 : 0) };
	send_event(e);
}

@interface ScreenView : NSView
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
	/* Command shortcuts go to Windows too (as Ctrl), not to this app */
	if (event.type == NSEventTypeKeyDown) { send_key(event.keyCode, 1); return YES; }
	return NO;
}
- (void)flagsChanged:(NSEvent *)event
{
	static uint8_t down[128];
	unsigned short k = event.keyCode;
	if (k >= 128) return;
	if (k == 0x39) { send_key(k, 1); send_key(k, 0); return; }	/* Caps Lock: one press per change */
	down[k] = !down[k];
	send_key(k, down[k]);
}

- (void)mouse:(NSEvent *)event buttons:(uint16_t)buttons
{
	NSPoint p = [self convertPoint:event.locationInWindow fromView:nil];
	double fx = p.x / self.bounds.size.width, fy = p.y / self.bounds.size.height;
	if (fx < 0) fx = 0; if (fx > 1) fx = 1; if (fy < 0) fy = 0; if (fy > 1) fy = 1;
	input_event e = { .kind = 2, .flags = 1 /* MOUSE_MOVE_ABSOLUTE */, .buttons = buttons,
	                  .x = (int32_t)(fx * 65535), .y = (int32_t)(fy * 65535) };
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
	NSPoint p = [self convertPoint:event.locationInWindow fromView:nil];
	input_event e = { .kind = 2, .flags = 1, .buttons = 0x0400 /* MOUSE_WHEEL */, .wheel = (int16_t)steps,
	                  .x = (int32_t)(p.x / self.bounds.size.width * 65535), .y = (int32_t)(p.y / self.bounds.size.height * 65535) };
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
	self.window.acceptsMouseMovedEvents = YES;
	[self.window makeFirstResponder:self.view];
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
