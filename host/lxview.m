// SPDX-License-Identifier: GPL-3.0-or-later
/* liberoxs: the Windows screen in a Mac window.
 *
 * kstart (kscreen.c) starts this program with a shared memory object that
 * holds the screen (a page with a count of its changes, its width and its height, then
 * 32-bit pixels: blue, green, red, unused; rows top to bottom) and one end of a socket.
 * The window looks at the count about 60 times a second. When kstart ends, the socket closes and
 * the window goes; when this program ends, kstart does (it sees the socket close).
 *
 * The window can be resized, and fill the screen (its green button, or Ctrl-Cmd-F). Once
 * lxagent runs in Windows, Windows' screen takes the window's size; until then, and while
 * the window's edge is being dragged, the picture is scaled.
 *
 * What else goes over the socket (records of kind 4, kagent.h): the clipboard both ways,
 * Windows' pointer, files dropped here, web addresses Windows opens, the keyboard's layout.
 *
 *   lxview <memory fd> <its bytes> <socket fd> <pixels in a point> [full | windows]
 *                         windows: the screen itself is not shown; each window in it is one of the Mac's (Pieces, below)
 *   lxview size [full | windows]    prints the room for a window's content, or the whole screen, in points, its
 *                         pixels in a point, and the size of the largest screen in points
 *   lxview icon <folder>  draws the app's icon into it (tools/viewer.sh)
 *
 * LIBEROXS_CLIPBOARD=0: the Mac's clipboard and Windows' stay apart.
 * LIBEROXS_PASTEBOARD=<name>: another pasteboard of the Mac than the general one (for tests).
 * LIBEROXS_VIEW_SCRIPT="SECONDS size W H; SECONDS full; SECONDS snap FILE.png; SECONDS text T; SECONDS close":
 * a test of the window itself, in points; snap writes what it shows, and prints its state.
 */
#import <Carbon/Carbon.h>
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#include <sys/mman.h>
#include <math.h>

#include "kagent.h"

#define HEADER 4096
static const uint32_t *head;	/* the changes, the width, the height */
static const uint8_t *pixels;
static size_t memory;
static size_t width, height;	/* of the picture shown now */
static double density = 1;	/* Windows' pixels for each point */
static int sock = -1;
static int apart;		/* a window of the Mac's for each of Windows' */
static NSRect area;		/* where Windows' screen is on the Mac's then */

typedef struct { uint16_t kind, flags, code, buttons; int32_t x, y; int16_t wheel; uint16_t reserved; } input_event;

static void send_bytes(const void *p, size_t n)
{
	const char *at = p;
	while (n) {
		ssize_t w = write(sock, at, n);
		if (w < 0 && errno == EINTR) continue;
		if (w <= 0) return;	/* kstart is gone; the socket watcher ends us */
		at += w;
		n -= (size_t)w;
	}
}

static void send_event(input_event e) { send_bytes(&e, sizeof e); }

static void send_message(uint32_t type, NSData *data)
{
	if (data.length > AGENT_MOST) return;
	send_event((input_event){ .kind = 4, .code = (uint16_t)type, .x = (int32_t)data.length });
	send_bytes(data.bytes, data.length);
}

static void send_paths(uint8_t what, NSArray<NSURL *> *files)
{
	NSMutableData *d = [NSMutableData dataWithBytes:&what length:1];
	for (NSURL *u in files) {
		const char *p = u.fileURL ? u.path.fileSystemRepresentation : NULL;
		if (p) [d appendBytes:p length:strlen(p) + 1];
	}
	if (d.length > 1) send_message(VIEW_PATHS, d);
}

/* ---- the clipboard ---- */

static NSPasteboard *board;
static NSInteger seen;		/* its change count when we last looked or wrote */

/* a picture as a BMP file, the plainest kind: 32 bits, rows bottom to top */
static NSData *bmp(CGImageRef image)
{
	size_t w = CGImageGetWidth(image), h = CGImageGetHeight(image), row = w * 4;
	if (!w || !h || w > 20000 || h > 20000 || row * h + 54 > AGENT_MOST) return nil;
	NSMutableData *d = [NSMutableData dataWithLength:54 + row * h];
	uint8_t *p = d.mutableBytes;
	CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
	NSMutableData *top = [NSMutableData dataWithLength:row * h];
	CGContextRef c = CGBitmapContextCreate(top.mutableBytes, w, h, 8, row, space, kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst);
	CGColorSpaceRelease(space);
	if (!c) return nil;
	CGContextSetRGBFillColor(c, 1, 1, 1, 1);	/* what is see-through becomes white */
	CGContextFillRect(c, CGRectMake(0, 0, w, h));
	CGContextDrawImage(c, CGRectMake(0, 0, w, h), image);
	CGContextRelease(c);
	uint32_t total = (uint32_t)d.length, v[] = { 40, (uint32_t)w, (uint32_t)h, 1 | 32 << 16, 0, (uint32_t)(row * h), 2835, 2835, 0, 0 }, at = 54;
	p[0] = 'B'; p[1] = 'M';
	memcpy(p + 2, &total, 4);
	memcpy(p + 10, &at, 4);
	memcpy(p + 14, v, 40);
	for (size_t y = 0; y < h; y++) memcpy(p + 54 + (h - 1 - y) * row, (const uint8_t *)top.bytes + y * row, row);
	return d;
}

/* something new on the Mac's clipboard? Then Windows gets it. Looked at only while this app is in front. */
static void look_at_board(void)
{
	if (!board || board.changeCount == seen) return;
	seen = board.changeCount;
	NSArray *files = [board readObjectsForClasses:@[ NSURL.class ] options:@{ NSPasteboardURLReadingFileURLsOnlyKey: @YES }];
	if (files.count) { send_paths(AGENT_FILES, files); return; }
	NSString *text = [board stringForType:NSPasteboardTypeString];
	if (text) {
		send_message(AGENT_TEXT, [[text stringByReplacingOccurrencesOfString:@"\r\n" withString:@"\n"] dataUsingEncoding:NSUTF16LittleEndianStringEncoding]);
		return;
	}
	NSData *image = [board dataForType:NSPasteboardTypePNG] ?: [board dataForType:NSPasteboardTypeTIFF];
	CGImageRef i = image ? [NSBitmapImageRep imageRepWithData:image].CGImage : NULL;
	NSData *d = i ? bmp(i) : nil;
	if (d) send_message(AGENT_PICTURE, d);
}

static int awaited;		/* Windows has files for the clipboard and copies them out when the user leaves the window */

static void files_to_board(NSData *data)
{
	NSMutableArray<NSURL *> *files = [NSMutableArray new];
	const char *p = data.bytes, *end = p + data.length;
	for (; p < end; p += strnlen(p, (size_t)(end - p)) + 1) {
		NSString *path = [NSFileManager.defaultManager stringWithFileSystemRepresentation:p length:strnlen(p, (size_t)(end - p))];
		if (path.length) [files addObject:[NSURL fileURLWithPath:path]];
	}
	if (awaited && board.changeCount != seen) { awaited = 0; return; }	/* something newer was copied on the Mac meanwhile */
	awaited = !files.count;
	[board clearContents];	/* with none yet: not what was there before */
	if (files.count) [board writeObjects:files];
	seen = board.changeCount;
}

static void to_board(uint32_t type, NSData *data)
{
	if (!board) return;
	if (type == AGENT_FILES) { files_to_board(data); return; }
	awaited = 0;
	if (type == AGENT_TEXT) {
		NSString *text = [[NSString alloc] initWithData:data encoding:NSUTF16LittleEndianStringEncoding];
		if (!text) return;
		[board clearContents];
		[board setString:text forType:NSPasteboardTypeString];
	} else {
		NSBitmapImageRep *r = [NSBitmapImageRep imageRepWithData:data];
		NSData *png = [r representationUsingType:NSBitmapImageFileTypePNG properties:@{}], *tiff = r.TIFFRepresentation;
		if (!png || !tiff) return;
		[board clearContents];
		[board setData:png forType:NSPasteboardTypePNG];
		[board setData:tiff forType:NSPasteboardTypeTIFF];
	}
	seen = board.changeCount;
}

/* ---- the keyboard ---- */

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


/* the Mac's layouts and Windows' of the same country or kind; others stay the US one */
static uint32_t windows_layout(void)
{
	static const struct { const char *mac; uint32_t windows; } same[] = {
		{ "US", 0x409 }, { "ABC", 0x409 }, { "Australian", 0x409 }, { "Canadian", 0x409 }, { "USExtended", 0x409 }, { "USInternational-PC", 0x20409 },
		{ "Dvorak", 0x10409 }, { "Colemak", 0x409 }, { "British", 0x809 }, { "British-PC", 0x809 }, { "Irish", 0x1809 },
		{ "German", 0x407 }, { "German-DIN-2137", 0x407 }, { "Austrian", 0x407 }, { "ABC-QWERTZ", 0x407 }, { "SwissGerman", 0x807 }, { "SwissFrench", 0x100C },
		{ "French", 0x40C }, { "French-PC", 0x40C }, { "French-numerical", 0x40C }, { "ABC-AZERTY", 0x40C }, { "Belgian", 0x80C },
		{ "Canadian-CSA", 0x1009 }, { "CanadianFrench-PC", 0x1009 }, { "Spanish", 0x40A }, { "Spanish-ISO", 0x40A }, { "LatinAmerican", 0x80A },
		{ "Italian", 0x410 }, { "Italian-Pro", 0x410 }, { "Portuguese", 0x816 }, { "Brazilian", 0x416 }, { "Brazilian-ABNT2", 0x416 }, { "Brazilian-Pro", 0x416 },
		{ "Dutch", 0x413 }, { "Danish", 0x406 }, { "Norwegian", 0x414 }, { "Swedish", 0x41D }, { "Swedish-Pro", 0x41D }, { "Finnish", 0x40B },
		{ "Icelandic", 0x40F }, { "Polish", 0x10415 }, { "PolishPro", 0x415 }, { "Czech", 0x405 }, { "Czech-QWERTY", 0x10405 }, { "Slovak", 0x41B },
		{ "Hungarian", 0x40E }, { "Romanian", 0x418 }, { "Croatian", 0x41A }, { "Slovenian", 0x424 }, { "Serbian", 0xC1A }, { "Bulgarian", 0x402 },
		{ "Russian", 0x419 }, { "RussianWin", 0x419 }, { "Ukrainian", 0x422 }, { "Ukrainian-PC", 0x422 }, { "Byelorussian", 0x423 },
		{ "Greek", 0x408 }, { "Turkish-QWERTY", 0x41F }, { "Turkish-QWERTY-PC", 0x41F }, { "Turkish", 0x1041F }, { "Hebrew", 0x40D }, { "Arabic", 0x401 },
		{ "Estonian", 0x425 }, { "Latvian", 0x426 }, { "Lithuanian", 0x427 }, { "Thai", 0x41E },
	};
	TISInputSourceRef source = TISCopyCurrentKeyboardLayoutInputSource();
	NSString *name = source ? (__bridge NSString *)TISGetInputSourceProperty(source, kTISPropertyInputSourceID) : nil;
	uint32_t found = 0;
	for (unsigned i = 0; i < sizeof same / sizeof *same; i++)
		if ([name isEqualToString:[@"com.apple.keylayout." stringByAppendingString:@(same[i].mac)]]) found = same[i].windows;
	if (source) CFRelease(source);
	return found;
}

/* a layout with no match leaves Windows' as it is; Windows' own setting counts then */
static void send_layout(void)
{
	static uint32_t sent;
	uint32_t k = windows_layout();
	if (!k || k == sent) return;
	sent = k;
	send_message(AGENT_LAYOUT, [NSData dataWithBytes:&k length:4]);
}

static uint8_t held[128];	/* the keys Windows has as down */

static void send_key(unsigned short mac, int down)
{
	/* on a European Mac keyboard these two have each other's codes */
	if ((mac == 0x0A || mac == 0x32) && KBGetLayoutType(LMGetKbdType()) == kKeyboardISO) mac ^= 0x0A ^ 0x32;
	uint16_t s = mac < 128 ? scan[mac] : 0;
	if (!s) return;
	held[mac] = down;
	input_event e = { .kind = 1, .code = s & 0xFF, .flags = (down ? 0 : 1) | ((s >> 8) == 0xE0 ? 2 : 0) };
	send_event(e);
}

/* the Mac tells only the active app of a key let go: with Cmd-Tab, Windows would keep Ctrl down */
static void release_keys(void)
{
	for (unsigned short k = 0; k < 128; k++) if (held[k]) {
		held[k] = 0;
		send_event((input_event){ .kind = 1, .code = scan[k] & 0xFF, .flags = 1 | ((scan[k] >> 8) == 0xE0 ? 2 : 0) });
	}
}

static CGImageRef picture_now(void)
{
	static CGColorSpaceRef space;
	if (!space) space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
	CFDataRef data = CFDataCreate(NULL, pixels, width * height * 4);	/* a copy: the screen keeps changing */
	CGDataProviderRef provider = CGDataProviderCreateWithCFData(data);
	CGImageRef image = CGImageCreate(width, height, 8, 32, width * 4, space,
		kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst, provider, NULL, false, kCGRenderingIntentDefault);
	CGDataProviderRelease(provider);
	CFRelease(data);
	return image;
}

@interface ScreenView : NSView
@property (strong) NSCursor *pointer;
@property NSRect piece;		/* apart: the part of the screen it shows, in Windows' pixels */
@property uint32_t number;	/* and whose that is */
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
	/* hide, minimise, quit: the Mac's (in Windows: the Ctrl key itself) */
	NSEventModifierFlags m = event.modifierFlags & (NSEventModifierFlagCommand | NSEventModifierFlagControl | NSEventModifierFlagShift);
	if (m == NSEventModifierFlagCommand && (event.keyCode == 0x04 || event.keyCode == 0x2E || event.keyCode == 0x0C)) return NO;
	look_at_board();	/* before a paste */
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
	if (apart) return self.bounds;
	double s = MIN(v.width / width, v.height / height), w = width * s, h = height * s;
	return NSMakeRect((v.width - w) / 2, (v.height - h) / 2, w, h);
}
- (void)put:(NSPoint)p into:(input_event *)e
{
	NSRect r = self.picture;
	double fx = (p.x - r.origin.x) / r.size.width, fy = (p.y - r.origin.y) / r.size.height;
	if (apart) { fx = (self.piece.origin.x + p.x * density) / width; fy = (self.piece.origin.y + p.y * density) / height; }
	e->x = (int32_t)(MAX(0, MIN(1, fx)) * 65535);
	e->y = (int32_t)(MAX(0, MIN(1, fy)) * 65535);
}
- (void)place:(NSEvent *)event into:(input_event *)e
{
	if (apart && event.window) {	/* the window may be moving with the pointer: only the place on the screen counts */
		NSPoint p = NSEvent.mouseLocation;
		e->x = (int32_t)(MAX(0, MIN(1, (p.x - area.origin.x) * density / width)) * 65535);
		e->y = (int32_t)(MAX(0, MIN(1, (NSMaxY(area) - p.y) * density / height)) * 65535);
		return;
	}
	[self put:[self convertPoint:event.locationInWindow fromView:nil] into:e];
}
- (void)move:(NSPoint)p buttons:(uint16_t)buttons
{
	input_event e = { .kind = 2, .flags = 1, .buttons = buttons };
	[self put:p into:&e];
	send_event(e);
}
/* a whole number of the Mac's pixels for each of Windows': sharp; anything else is smoothed */
- (void)sharpness
{
	double s = apart ? self.window.backingScaleFactor / density : self.picture.size.width * self.window.backingScaleFactor / width;
	self.layer.magnificationFilter = fabs(s - round(s)) < 0.001 ? kCAFilterNearest : kCAFilterLinear;
}
- (void)setFrameSize:(NSSize)size { [super setFrameSize:size]; [self sharpness]; [self.window invalidateCursorRectsForView:self]; }
- (void)resetCursorRects { if (self.pointer) [self addCursorRect:self.picture cursor:self.pointer]; }

/* files from the Finder: Windows gets the pointer there, then the files */
- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)drag { (void)drag; return NSDragOperationCopy; }
- (NSDragOperation)draggingUpdated:(id<NSDraggingInfo>)drag
{
	NSPoint p = [self convertPoint:drag.draggingLocation fromView:nil];
	[self move:p buttons:0];
	return NSDragOperationCopy;
}
- (BOOL)performDragOperation:(id<NSDraggingInfo>)drag
{
	NSArray *files = [drag.draggingPasteboard readObjectsForClasses:@[ NSURL.class ] options:@{ NSPasteboardURLReadingFileURLsOnlyKey: @YES }];
	[self move:[self convertPoint:drag.draggingLocation fromView:nil] buttons:0];
	send_paths(AGENT_DROP, files);
	[NSApp activateIgnoringOtherApps:YES];
	return files.count > 0;
}
- (void)viewDidChangeBackingProperties { [super viewDidChangeBackingProperties]; [self sharpness]; }

- (void)mouse:(NSEvent *)event buttons:(uint16_t)buttons
{
	input_event e = { .kind = 2, .flags = 1 /* MOUSE_MOVE_ABSOLUTE */, .buttons = buttons };
	[self place:event into:&e];
	send_event(e);
}
/* the Mac tells only the window with the keyboard where the pointer goes: menus need it too */
- (void)updateTrackingAreas
{
	[super updateTrackingAreas];
	if (!apart || self.trackingAreas.count) return;
	[self addTrackingArea:[[NSTrackingArea alloc] initWithRect:NSZeroRect options:NSTrackingMouseMoved | NSTrackingMouseEnteredAndExited |
		NSTrackingActiveAlways | NSTrackingInVisibleRect owner:self userInfo:nil]];
}
- (void)mouseEntered:(NSEvent *)e { [self mouse:e buttons:0]; }
- (void)mouseExited:(NSEvent *)e { [self mouse:e buttons:0]; }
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
	if (apart) return;	/* Pieces */
	size_t w = head[1], h = head[2];
	if (!w || !h || HEADER + w * h * 4 > memory) return;
	if (w != width || h != height) {
		width = w;
		height = h;
		[self sharpness];
		[self.window invalidateCursorRectsForView:self];
		[(id)self.window.delegate performSelector:@selector(screenChanged)];
	}
	CGImageRef image = picture_now();
	self.layer.contents = (__bridge id)image;
	CGImageRelease(image);
}
@end

static NSUInteger wcslen16(const uint16_t *s, NSUInteger most) { NSUInteger n = 0; while (n < most && s[n]) n++; return n; }

/* ---- a window of the Mac's for each of Windows' ----
 * Windows' screen is as large as the Mac's room beside the menu bar and the Dock, and nobody sees it. lxagent
 * tells where the windows are in it (AGENT_WINDOWS); each is a borderless window here, at the same place, that shows
 * that part of the screen. What covers it there covers it here as well, so the part is right wherever it can be seen. */
@interface Piece : NSWindow
@property BOOL tip;	/* a menu or the like */
@end
@implementation Piece
- (BOOL)canBecomeKeyWindow { return !self.tip; }
- (BOOL)canBecomeMainWindow { return !self.tip; }
- (NSRect)constrainFrameRect:(NSRect)r toScreen:(NSScreen *)s { (void)s; return r; }
@end

@interface Pieces : NSObject <NSWindowDelegate>
@property (strong) NSMutableDictionary<NSNumber *, Piece *> *all;
@property (strong) NSArray<NSNumber *> *order;	/* the top one first */
@property (strong) NSCursor *pointer;
@property uint32_t front;	/* Windows' */
@end
@implementation Pieces
- (void)show	/* the screen changed, or the windows did */
{
	if (head[1] != width || head[2] != height || !self.all.count) return;
	CGImageRef image = picture_now();
	[CATransaction begin];
	CATransaction.disableActions = YES;
	for (Piece *w in self.all.objectEnumerator) {
		ScreenView *v = (ScreenView *)w.contentView;
		if (w.miniaturized) continue;
		v.layer.contents = (__bridge id)image;
		v.layer.contentsRect = CGRectMake(v.piece.origin.x / width, v.piece.origin.y / height, v.piece.size.width / width, v.piece.size.height / height);
	}
	[CATransaction commit];
	CGImageRelease(image);
}
- (void)take:(NSData *)d
{
	const struct agent_window *list = d.bytes;
	NSUInteger n = d.length / sizeof *list;
	NSMutableArray<NSNumber *> *order = [NSMutableArray new];
	uint32_t was = self.front;
	self.front = 0;
	for (NSUInteger i = 0; i < n; i++) if (list[i].is & 1) self.front = list[i].number;
	for (NSUInteger i = 0; i < n; i++) {
		const struct agent_window *a = &list[i];
		NSNumber *key = @(a->number);
		Piece *w = self.all[key];
		[order addObject:key];
		if ((a->is & 4) && w) { if (!w.miniaturized) [w miniaturize:nil]; continue; }
		NSRect at = NSMakeRect(area.origin.x + a->x / density, NSMaxY(area) - (a->y + a->h) / density, a->w / density, a->h / density);
		if (!w) {
			w = [[Piece alloc] initWithContentRect:at styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskMiniaturizable backing:NSBackingStoreBuffered defer:NO];
			w.releasedWhenClosed = NO;
			w.animationBehavior = NSWindowAnimationBehaviorNone;
			w.tip = (a->is & 2) != 0;
			w.hasShadow = YES;
			w.delegate = self;
			ScreenView *v = [[ScreenView alloc] initWithFrame:NSMakeRect(0, 0, at.size.width, at.size.height)];
			v.wantsLayer = YES;
			v.layer.contentsGravity = kCAGravityResize;
			v.number = a->number;
			v.pointer = self.pointer;
			[v registerForDraggedTypes:@[ NSPasteboardTypeFileURL ]];
			w.contentView = v;
			[w makeFirstResponder:v];
			self.all[key] = w;
		}
		if (w.miniaturized) [w deminiaturize:nil];
		NSString *t = [NSString stringWithCharacters:a->title length:wcslen16(a->title, 64)];
		if (![w.title isEqualToString:t]) { w.title = t; if (!w.tip && t.length) [NSApp changeWindowsItem:w title:t filename:NO]; }
		((ScreenView *)w.contentView).piece = NSMakeRect(a->x, a->y, a->w, a->h);
		if (!NSEqualRects(w.frame, at)) [w setFrame:at display:NO];
	}
	for (NSNumber *key in self.all.allKeys) if (![order containsObject:key]) { [self.all[key] orderOut:nil]; self.all[key].delegate = nil; [self.all removeObjectForKey:key]; }
	[self show];
	if (![order isEqual:self.order]) {
		/* in Windows' order. While another app is in front only new ones are put on the screen, behind nothing of its own */
		Piece *above = nil;
		for (NSNumber *key in order) {
			Piece *w = self.all[key];
			if (w.miniaturized || (!NSApp.active && w.visible)) continue;
			if (above) [w orderWindow:NSWindowBelow relativeTo:above.windowNumber]; else [w orderFront:nil];
			above = w;
		}
	}
	self.order = order;
	static int begun;	/* macOS gives the keyboard to an app only once it has a window */
	if (!begun && self.front) { begun = 1; [NSApp activateIgnoringOtherApps:YES]; }
	if (self.front != was || !NSApp.keyWindow) [self keyboard];
}
- (void)keyboard { if (self.front && NSApp.active) [self.all[@(self.front)] makeKeyWindow]; }	/* to the one that has it in Windows */
- (void)windowDidBecomeKey:(NSNotification *)note	/* by a click Windows sees too, or from the Dock, the Window menu, Mission Control */
{
	uint32_t n = ((ScreenView *)((NSWindow *)note.object).contentView).number;
	if (n != self.front) send_message(AGENT_FRONT, [NSData dataWithBytes:&n length:4]);
}
- (void)windowDidDeminiaturize:(NSNotification *)note
{
	uint32_t n = ((ScreenView *)((NSWindow *)note.object).contentView).number;
	send_message(AGENT_FRONT, [NSData dataWithBytes:&n length:4]);
}
- (void)windowDidResignKey:(NSNotification *)note { (void)note; release_keys(); }
- (void)setCursor:(NSCursor *)c
{
	self.pointer = c;
	for (Piece *w in self.all.objectEnumerator) { ((ScreenView *)w.contentView).pointer = c; [w invalidateCursorRectsForView:w.contentView]; }
}
@end

@interface Viewer : NSObject <NSApplicationDelegate, NSWindowDelegate>
@property (strong) NSWindow *window;
@property (strong) ScreenView *view;
@property (strong) dispatch_source_t gone;
@property (strong) NSMutableData *in;	/* from kstart, not yet whole */
@property BOOL follows;			/* lxagent is there: Windows' screen takes the window's size */
@property BOOL closing;
@property (strong) Pieces *pieces;
@end

#define STYLE (NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable)
static int full;

/* the largest content of a window on the Mac's screen, beside the menu bar and the Dock */
static NSSize room(void)
{
	NSScreen *s = NSScreen.mainScreen;
	if (apart) return s.visibleFrame.size;
	return full ? s.frame.size : [NSWindow contentRectForFrameRect:s.visibleFrame styleMask:STYLE].size;
}

static NSString *app_name(void) { return @"liberoxs"; }
static NSString *title(void)	/* with the environment's name (tools/liberoxs --env) */
{
	const char *n = getenv("LIBEROXS_NAME");
	return n && *n ? [NSString stringWithFormat:@"%s - liberoxs", n] : app_name();
}

@implementation Viewer
- (void)menus
{
	NSMenu *bar = [NSMenu new], *app = [NSMenu new], *view = [[NSMenu alloc] initWithTitle:@"View"], *window = [[NSMenu alloc] initWithTitle:@"Window"];
	NSString *name = app_name();
	[app addItemWithTitle:[@"About " stringByAppendingString:name] action:@selector(orderFrontStandardAboutPanel:) keyEquivalent:@""];
	[app addItem:NSMenuItem.separatorItem];
	[app addItemWithTitle:[@"Hide " stringByAppendingString:name] action:@selector(hide:) keyEquivalent:@"h"];
	[app addItemWithTitle:@"Hide Others" action:@selector(hideOtherApplications:) keyEquivalent:@""];
	[app addItemWithTitle:@"Show All" action:@selector(unhideAllApplications:) keyEquivalent:@""];
	[app addItem:NSMenuItem.separatorItem];
	[app addItemWithTitle:@"Shut Down Windows" action:@selector(shutDown:) keyEquivalent:@"q"];
	[app addItemWithTitle:@"Stop Windows Now" action:@selector(stopNow:) keyEquivalent:@""];
	[view addItemWithTitle:@"Enter Full Screen" action:@selector(toggleFullScreen:) keyEquivalent:@"f"].keyEquivalentModifierMask =
		NSEventModifierFlagCommand | NSEventModifierFlagControl;
	[window addItemWithTitle:@"Minimize" action:@selector(performMiniaturize:) keyEquivalent:@"m"];
	[window addItemWithTitle:@"Zoom" action:@selector(performZoom:) keyEquivalent:@""];
	for (NSMenu *m in @[ app, view, window ]) [bar addItemWithTitle:@"" action:NULL keyEquivalent:@""].submenu = m;
	NSApp.mainMenu = bar;
	NSApp.windowsMenu = window;
}
- (void)oneWindow
{
	NSSize most = [NSWindow contentRectForFrameRect:NSScreen.mainScreen.visibleFrame styleMask:STYLE].size;
	double fit = MIN(1, MIN(most.width / (width / density), most.height / (height / density)));
	NSRect frame = NSMakeRect(0, 0, floor(width / density * fit), floor(height / density * fit));
	self.window = [[NSWindow alloc] initWithContentRect:frame
		styleMask:STYLE
		backing:NSBackingStoreBuffered defer:NO];
	self.window.title = title();
	self.window.delegate = self;
	self.window.contentAspectRatio = NSMakeSize(width, height);
	self.window.contentMinSize = NSMakeSize(width / density / 4, height / density / 4);
	self.window.collectionBehavior = NSWindowCollectionBehaviorFullScreenPrimary;
	self.view = [[ScreenView alloc] initWithFrame:frame];
	self.view.wantsLayer = YES;
	self.view.layer.contentsGravity = kCAGravityResizeAspect;
	self.view.layer.backgroundColor = NSColor.blackColor.CGColor;
	[self.view registerForDraggedTypes:@[ NSPasteboardTypeFileURL ]];
	self.window.contentView = self.view;
	[self.view sharpness];
	self.window.acceptsMouseMovedEvents = YES;
	[self.window makeFirstResponder:self.view];
	[self.window center];
}
- (void)applicationDidFinishLaunching:(NSNotification *)note
{
	if (apart) {
		NSRect v = NSScreen.mainScreen.visibleFrame;
		area = NSMakeRect(v.origin.x, NSMaxY(v) - height / density, width / density, height / density);
		self.pieces = [Pieces new];
		self.pieces.all = [NSMutableDictionary new];
	} else [self oneWindow];
	[self menus];
	[self.window makeKeyAndOrderFront:nil];
	[NSApp activateIgnoringOtherApps:YES];
	if (full) [self.window toggleFullScreen:nil];

	[NSTimer scheduledTimerWithTimeInterval:1.0 / 60 repeats:YES block:^(NSTimer *t) {
		(void)t;
		static uint32_t shown;
		static int turns;
		uint32_t now = __atomic_load_n(head, __ATOMIC_ACQUIRE);
		if (now != shown) { shown = now; self.view.needsDisplay = YES; [self.pieces show]; }
		if (++turns % 30 == 0 && NSApp.active) look_at_board();
	}];

	/* kstart has ended when its end of the socket closes */
	self.in = [NSMutableData new];
	dispatch_source_t gone = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, sock, 0, dispatch_get_main_queue());
	dispatch_source_set_event_handler(gone, ^{
		static char b[1 << 16];
		ssize_t n = read(sock, b, sizeof b);
		if (n <= 0) { [NSApp terminate:nil]; return; }
		[self.in appendBytes:b length:(NSUInteger)n];
		[self take];
	});
	dispatch_resume(gone);
	self.gone = gone;	/* kept while the app runs */
	if (getenv("LIBEROXS_VIEW_SCRIPT")) [self script:@(getenv("LIBEROXS_VIEW_SCRIPT"))];
	send_layout();
	[NSDistributedNotificationCenter.defaultCenter addObserverForName:(__bridge NSString *)kTISNotifySelectedKeyboardInputSourceChanged
		object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *n) { (void)n; send_layout(); }];
}

/* the records of kind 4 that are whole */
- (void)take
{
	size_t at = 0;
	const uint8_t *p = self.in.bytes;
	while (self.in.length - at >= sizeof(input_event)) {
		input_event e;
		memcpy(&e, p + at, sizeof e);
		size_t bytes = (uint32_t)e.x;
		if (self.in.length - at - sizeof e < bytes) break;
		NSData *d = [self.in subdataWithRange:NSMakeRange(at + sizeof e, bytes)];
		at += sizeof e + bytes;
		if (e.kind == 4) [self message:e.code data:d];
	}
	if (at) [self.in replaceBytesInRange:NSMakeRange(0, at) withBytes:NULL length:0];
}

- (void)message:(uint32_t)type data:(NSData *)d
{
	if (type == AGENT_TEXT || type == AGENT_PICTURE || type == AGENT_FILES) to_board(type, d);
	else if (type == AGENT_LINK) {
		NSURL *u = [NSURL URLWithString:[[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding] ?: @""];
		if ([@[ @"http", @"https" ] containsObject:u.scheme.lowercaseString ?: @""]) [NSWorkspace.sharedWorkspace openURL:u];
	} else if (type == AGENT_HELLO) {
		if (apart) return;
		if (!self.follows) {
			self.follows = YES;
			self.window.contentResizeIncrements = NSMakeSize(1, 1);	/* any shape */
			self.window.contentMinSize = NSMakeSize(640, 480);
		}
		[self askSize];
	} else if (type == VIEW_POINTER) [self pointer:d];
	else if (type == AGENT_WINDOWS && apart) [self.pieces take:d];
}

- (void)pointer:(NSData *)d
{
	const uint32_t *v = d.bytes;
	if (d.length < 20 || d.length < 20 + (size_t)v[1] * v[2] * 4) return;
	NSImage *image;
	NSPoint hot = NSZeroPoint;
	if (!v[0] || !v[1] || !v[2]) image = [[NSImage alloc] initWithSize:NSMakeSize(1, 1)];	/* Windows hides it */
	else {
		NSData *own = [d subdataWithRange:NSMakeRange(20, (size_t)v[1] * v[2] * 4)];
		CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
		CGDataProviderRef provider = CGDataProviderCreateWithCFData((__bridge CFDataRef)own);
		CGImageRef i = CGImageCreate(v[1], v[2], 8, 32, v[1] * 4, space, kCGBitmapByteOrder32Little | kCGImageAlphaFirst,
			provider, NULL, false, kCGRenderingIntentDefault);
		image = [[NSImage alloc] initWithCGImage:i size:NSMakeSize(v[1] / density, v[2] / density)];
		hot = NSMakePoint(v[3] / density, v[4] / density);
		CGImageRelease(i);
		CGDataProviderRelease(provider);
		CGColorSpaceRelease(space);
	}
	self.view.pointer = [[NSCursor alloc] initWithImage:image hotSpot:hot];
	[self.pieces setCursor:[[NSCursor alloc] initWithImage:image hotSpot:hot]];
	[self.window invalidateCursorRectsForView:self.view];
}

/* the window has a size that Windows' screen should take */
static int32_t asked_w, asked_h;
- (void)askSize
{
	if (!self.follows) return;
	NSSize s = self.view.bounds.size;
	asked_w = (int32_t)round(s.width * density) & ~7;
	asked_h = (int32_t)round(s.height * density);
	send_event((input_event){ .kind = 5, .x = asked_w, .y = asked_h });
}
- (void)windowDidResize:(NSNotification *)note
{
	(void)note;
	[NSObject cancelPreviousPerformRequestsWithTarget:self selector:@selector(askSize) object:nil];
	[self performSelector:@selector(askSize) withObject:nil afterDelay:0.2 inModes:@[ NSRunLoopCommonModes ]];
}
/* Windows' screen has another size now: not the one asked for, then Windows' own settings chose it, and the window takes it */
- (void)screenChanged
{
	if (!self.follows) { self.window.contentAspectRatio = NSMakeSize(width, height); return; }
	if (((int32_t)width == asked_w && (int32_t)height == asked_h) || (self.window.styleMask & NSWindowStyleMaskFullScreen) || self.window.inLiveResize) return;
	NSSize most = [NSWindow contentRectForFrameRect:(self.window.screen ?: NSScreen.mainScreen).visibleFrame styleMask:STYLE].size;
	if (width / density > most.width || height / density > most.height) return;	/* larger than the Mac's: scaled */
	asked_w = (int32_t)width;
	asked_h = (int32_t)height;
	[self.window setContentSize:NSMakeSize(width / density, height / density)];
	[NSObject cancelPreviousPerformRequestsWithTarget:self selector:@selector(askSize) object:nil];
}

- (void)script:(NSString *)all
{
	for (NSString *one in [all componentsSeparatedByString:@";"]) {
		NSArray<NSString *> *w = [[one stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet] componentsSeparatedByString:@" "];
		if (w.count < 2) continue;
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(w[0].doubleValue * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
			if ([w[1] isEqual:@"windows"] && w.count == 3) {	/* each window: where it is, and its picture in FOLDER */
				for (NSNumber *key in self.pieces.order) {
					Piece *p = self.pieces.all[key];
					ScreenView *v = (ScreenView *)p.contentView;
					NSRect f = p.frame, c = v.piece;
					fprintf(stderr, "lxview: window %x \"%s\" at %g,%g %gx%g, shows %g,%g %gx%g, key %d, seen %d, minimised %d, number %ld\n", key.unsignedIntValue, p.title.UTF8String,
						f.origin.x, f.origin.y, f.size.width, f.size.height, c.origin.x, c.origin.y, c.size.width, c.size.height, p.keyWindow, p.visible, p.miniaturized, (long)p.windowNumber);
					CGImageRef i = (__bridge CGImageRef)v.layer.contents, part = i ? CGImageCreateWithImageInRect(i, c) : NULL;
					if (part) [[[[NSBitmapImageRep alloc] initWithCGImage:part] representationUsingType:NSBitmapImageFileTypePNG properties:@{}] writeToFile:[NSString stringWithFormat:@"%@/%x.png", w[2], key.unsignedIntValue] atomically:NO];
					if (part) CGImageRelease(part);
				}
			}
			else if ([w[1] isEqual:@"restore"]) { for (Piece *p in self.pieces.all.objectEnumerator) if (p.miniaturized) [p deminiaturize:nil]; }	/* as from the Dock */
			else if ([w[1] isEqual:@"size"] && w.count == 4) [self.window setContentSize:NSMakeSize(w[2].doubleValue, w[3].doubleValue)];
			else if ([w[1] isEqual:@"full"]) [self.window toggleFullScreen:nil];
			else if ([w[1] isEqual:@"close"]) [self.window performClose:nil];
			else if ([w[1] isEqual:@"text"] && w.count == 3 && board != NSPasteboard.generalPasteboard) {
				[board clearContents];
				[board setString:w[2] forType:NSPasteboardTypeString];
			} else if ([w[1] isEqual:@"leave"]) send_message(AGENT_WANT, NSData.data);
			else if ([w[1] isEqual:@"files"] && board != NSPasteboard.generalPasteboard) {	/* as the Finder sees it when it pastes */
				for (NSURL *u in [board readObjectsForClasses:@[ NSURL.class ] options:@{ NSPasteboardURLReadingFileURLsOnlyKey: @YES }])
					fprintf(stderr, "lxview: file %s, %llu bytes\n", u.path.UTF8String, [NSFileManager.defaultManager attributesOfItemAtPath:u.path error:nil].fileSize);
			} else if ([w[1] isEqual:@"snap"] && w.count == 3) {
				NSSize v = self.view.bounds.size, c = self.view.pointer.image.size;
				fprintf(stderr, "lxview: view %gx%g points, screen %zux%zu, follows %d, front %d, pointer %gx%g, clipboard \"%s\"\n", v.width, v.height, width, height,
					self.follows, NSApp.active, c.width, c.height, board != NSPasteboard.generalPasteboard ? [board stringForType:NSPasteboardTypeString].UTF8String ?: "" : "not looked at");
				CGImageRef i = (__bridge CGImageRef)self.view.layer.contents;
				if (i) [[[[NSBitmapImageRep alloc] initWithCGImage:i] representationUsingType:NSBitmapImageFileTypePNG properties:@{}] writeToFile:w[2] atomically:NO];
			}
		});
	}
}

/* closing: Windows shuts down, and asks about what is not saved; a second time: at once */
- (BOOL)windowShouldClose:(NSWindow *)w
{
	(void)w;
	if (self.closing || !self.follows) return YES;
	self.closing = YES;
	self.window.title = [title() stringByAppendingString:@" (shutting down; close again to stop now)"];
	send_event((input_event){ .kind = 3 });
	/* the user may have answered Cancel */
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		self.closing = NO;
		self.window.title = title();
	});
	return NO;
}
- (void)shutDown:(id)sender { (void)sender; if (apart) send_event((input_event){ .kind = 3 }); else [self.window performClose:nil]; }
- (void)stopNow:(id)sender { (void)sender; [NSApp terminate:nil]; }
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)app { (void)app; return NSTerminateNow; }

- (void)application:(NSApplication *)app openURLs:(NSArray<NSURL *> *)urls { (void)app; send_paths(AGENT_OPEN, urls); }
- (void)applicationDidBecomeActive:(NSNotification *)note { (void)note; look_at_board(); if (!NSApp.keyWindow) [self.pieces keyboard]; }
- (void)applicationDidResignActive:(NSNotification *)note { (void)note; if (awaited) send_message(AGENT_WANT, NSData.data); }
- (void)windowDidResignKey:(NSNotification *)note { (void)note; release_keys(); }
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)app { (void)app; return !apart; }
@end

/* the icon: a window on a desk, in the shape of the Mac's icons */
static int draw_icons(const char *folder)
{
	static const int sizes[] = { 16, 32, 64, 128, 256, 512, 1024 };
	for (unsigned n = 0; n < sizeof sizes / sizeof *sizes; n++) {
		int px = sizes[n];
		NSBitmapImageRep *r = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL pixelsWide:px pixelsHigh:px bitsPerSample:8
			samplesPerPixel:4 hasAlpha:YES isPlanar:NO colorSpaceName:NSDeviceRGBColorSpace bytesPerRow:0 bitsPerPixel:0];
		NSGraphicsContext.currentContext = [NSGraphicsContext graphicsContextWithBitmapImageRep:r];
		NSAffineTransform *t = [NSAffineTransform transform];
		[t scaleBy:px / 1024.0];
		[t concat];
		NSBezierPath *body = [NSBezierPath bezierPathWithRoundedRect:NSMakeRect(100, 100, 824, 824) xRadius:185 yRadius:185];
		[[[NSGradient alloc] initWithStartingColor:[NSColor colorWithSRGBRed:.05 green:.30 blue:.42 alpha:1]
			endingColor:[NSColor colorWithSRGBRed:.16 green:.62 blue:.66 alpha:1]] drawInBezierPath:body angle:90];
		NSBezierPath *w = [NSBezierPath bezierPathWithRoundedRect:NSMakeRect(240, 280, 544, 440) xRadius:36 yRadius:36];
		[NSColor.whiteColor set];
		[w fill];
		[NSGraphicsContext saveGraphicsState];
		[w addClip];
		[[NSColor colorWithSRGBRed:.98 green:.66 blue:.24 alpha:1] set];
		NSRectFill(NSMakeRect(240, 620, 544, 100));
		[NSGraphicsContext restoreGraphicsState];
		[[NSColor colorWithSRGBRed:.05 green:.30 blue:.42 alpha:1] set];
		NSBezierPath *prompt = [NSBezierPath bezierPath];
		prompt.lineWidth = 40;
		prompt.lineCapStyle = NSLineCapStyleRound;
		prompt.lineJoinStyle = NSLineJoinStyleRound;
		[prompt moveToPoint:NSMakePoint(330, 530)];
		[prompt lineToPoint:NSMakePoint(420, 450)];
		[prompt lineToPoint:NSMakePoint(330, 370)];
		[prompt moveToPoint:NSMakePoint(480, 370)];
		[prompt lineToPoint:NSMakePoint(620, 370)];
		[prompt stroke];
		NSData *png = [r representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
		if (px <= 512) [png writeToFile:[NSString stringWithFormat:@"%s/icon_%dx%d.png", folder, px, px] atomically:NO];
		if (px >= 32) [png writeToFile:[NSString stringWithFormat:@"%s/icon_%dx%d@2x.png", folder, px / 2, px / 2] atomically:NO];
	}
	return 0;
}

int main(int argc, char **argv)
{
	full = !strcmp(argv[argc - 1], "full");
	apart = !strcmp(argv[argc - 1], "windows");
	if (argc > 1 && !strcmp(argv[1], "size")) {
		@autoreleasepool {
			NSSize s = room();
			double w = 0, h = 0;
			for (NSScreen *one in NSScreen.screens) { w = MAX(w, one.frame.size.width); h = MAX(h, one.frame.size.height); }
			printf("%d %d %d %d %d\n", (int)s.width, (int)s.height, (int)round(NSScreen.mainScreen.backingScaleFactor), (int)w, (int)h);
		}
		return 0;
	}
	if (argc == 3 && !strcmp(argv[1], "icon")) { @autoreleasepool { return draw_icons(argv[2]); } }
	if (argc != 5 + full + apart) {
		fprintf(stderr, "usage: lxview <memory fd> <its bytes> <socket fd> <pixels in a point> [full | windows]\n");
		return 2;
	}
	int fd = atoi(argv[1]);
	memory = strtoul(argv[2], NULL, 10);
	sock = atoi(argv[3]);
	density = MAX(1, atof(argv[4]));
	head = mmap(NULL, memory, PROT_READ, MAP_SHARED, fd, 0);
	if (head == MAP_FAILED || !(width = head[1]) || !(height = head[2]) || HEADER + width * height * 4 > memory) {
		perror("lxview: the screen memory");
		return 1;
	}
	pixels = (const uint8_t *)head + HEADER;
	signal(SIGPIPE, SIG_IGN);
	@autoreleasepool {
		const char *off = getenv("LIBEROXS_CLIPBOARD"), *name = getenv("LIBEROXS_PASTEBOARD");
		if (!off || strcmp(off, "0")) board = name ? [NSPasteboard pasteboardWithName:@(name)] : NSPasteboard.generalPasteboard;
		seen = -1;
		NSApplication *app = [NSApplication sharedApplication];
		app.activationPolicy = NSApplicationActivationPolicyRegular;
		Viewer *viewer = [Viewer new];
		app.delegate = viewer;
		[app run];
	}
	return 0;
}
