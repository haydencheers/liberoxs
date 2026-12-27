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
 *   lxview <the same four> program <left> <top> <number>    the Mac app of one program then: Hub, below, starts it
 *   an app of ~/.liberoxs/programs without arguments: the user clicked it in the Dock (Starter, below)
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
#include <fcntl.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <math.h>

#include "kagent.h"
#include "kterm.h"

#define HEADER 4096
static const uint32_t *head;	/* the changes, the width, the height */
static const uint8_t *pixels;
static size_t memory;
static size_t width, height;	/* of the picture shown now */
static double density = 1;	/* Windows' pixels for each point */
static int sock = -1;
extern char **environ;
static int apart;		/* a window of the Mac's for each of Windows' */
static int memory_fd;
static int hub;			/* apart: this one only starts the programs' apps */
static uint32_t mine;		/* apart: the program whose app this is */
static int mine_known;		/* started from the Dock: it has its program now */
static NSRect area;		/* where Windows' main screen is on the Mac's then */
static struct { int32_t x, y, w, h; } whole;	/* all of Windows' monitors, in its pixels, once it has the Mac's screens; w 0: only the main one */

typedef struct { uint16_t kind, flags, code, buttons; int32_t x, y; int16_t wheel; uint16_t reserved; } input_event;

static void send_bytes_to(int fd, const void *p, size_t n)
{
	const char *at = p;
	while (n) {
		ssize_t w = write(fd, at, n);
		if (w < 0 && errno == EINTR) continue;
		if (w <= 0) return;	/* kstart is gone; the socket watcher ends us */
		at += w;
		n -= (size_t)w;
	}
}

static void send_bytes(const void *p, size_t n) { send_bytes_to(sock, p, n); }
static void send_event(input_event e) { send_bytes(&e, sizeof e); }

static void send_message(uint32_t type, NSData *data)
{
	if (data.length > AGENT_MOST) return;
	send_event((input_event){ .kind = 4, .code = (uint16_t)type, .x = (int32_t)data.length });
	send_bytes(data.bytes, data.length);
}

static void send_number(uint32_t type, uint32_t n) { send_message(type, [NSData dataWithBytes:&n length:4]); }

/* the records that are whole; those of kind 4 have bytes after them */
static void records(NSMutableData *in, void (^each)(input_event e, NSData *d))
{
	size_t at = 0;
	const uint8_t *p = in.bytes;
	while (in.length - at >= sizeof(input_event)) {
		input_event e;
		memcpy(&e, p + at, sizeof e);
		size_t bytes = e.kind == 4 ? (uint32_t)e.x : 0;
		if (in.length - at - sizeof e < bytes) break;
		each(e, [in subdataWithRange:NSMakeRange(at + sizeof e, bytes)]);
		at += sizeof e + bytes;
	}
	if (at) [in replaceBytesInRange:NSMakeRange(0, at) withBytes:NULL length:0];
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
	if (apart && !hub) { send_message(VIEW_LOOK, NSData.data); return; }	/* one for all programs: Hub */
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

/* a place on Windows' desktop as its input takes it: win32k makes x * size >> 16 of it */
static void put_pixel(input_event *e, double x, double y)
{
	double w = whole.w ? whole.w : width, h = whole.w ? whole.h : height;
	if (whole.w) e->flags |= 2;	/* MOUSE_VIRTUAL_DESKTOP: over all monitors */
	x = MAX(0, MIN(w - 1, floor(x) - whole.x));
	y = MAX(0, MIN(h - 1, floor(y) - whole.y));
	e->x = (int32_t)MIN(65535, ceil(x * 65536 / w));
	e->y = (int32_t)MIN(65535, ceil(y * 65536 / h));
}

/* A window in full screen (Pieces): points of the Mac for each of Windows' pixels, 0 when none is; where on
 * the Mac's screen the top left of that window's picture is, and where it is on Windows' */
static double zoom;
static NSPoint zoom_at, zoom_from;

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
		if (event.type == NSEventTypeKeyDown && !event.isARepeat) {
			release_keys();
			if (apart) [NSApp sendAction:NSSelectorFromString(@"bigScreen:") to:self.window.delegate from:self.window];
			else [self.window toggleFullScreen:nil];
		}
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
	double each = zoom ? 1 / zoom : density;
	if (apart) { put_pixel(e, self.piece.origin.x + p.x * each, self.piece.origin.y + p.y * each); return; }
	e->x = (int32_t)(MAX(0, MIN(1, fx)) * 65535);
	e->y = (int32_t)(MAX(0, MIN(1, fy)) * 65535);
}
- (void)place:(NSEvent *)event into:(input_event *)e
{
	if (apart && event.window) {	/* the window may be moving with the pointer: only the place on the screen counts */
		NSPoint p = NSEvent.mouseLocation;
		if (zoom) put_pixel(e, zoom_from.x + (p.x - zoom_at.x) / zoom, zoom_from.y + (zoom_at.y - p.y) / zoom);
		else put_pixel(e, (p.x - area.origin.x) * density, (NSMaxY(area) - p.y) * density);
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
	double s = apart ? self.window.backingScaleFactor * (zoom ? zoom : 1 / density) : self.picture.size.width * self.window.backingScaleFactor / width;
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
 * tells where the windows are in it (AGENT_WINDOWS); each is a borderless window of its program's app (Hub, below),
 * at the same place. Windows keeps each window's pixels apart (kagent.h, struct agent_picture), so one shows all of
 * itself, whatever covers it there; without them it shows its part of the screen. */
@interface Piece : NSWindow
@property BOOL tip;	/* a menu or the like */
@property BOOL minimised;	/* in Windows, as far as we know */
@property (strong) NSData *shown;	/* its pixels, cut out of the screen */
@property BOOL own;		/* it has had its own pixels, changed so many times */
@property uint32_t changes;
@property uint32_t top, side;	/* pixels of Windows' title bar and border left out: the Mac's title bar is there */
@property double moved;		/* when the user last moved or sized it */
@end
@implementation Piece
- (BOOL)canBecomeKeyWindow { return !self.tip; }
- (BOOL)canBecomeMainWindow { return !self.tip; }
- (NSRect)constrainFrameRect:(NSRect)r toScreen:(NSScreen *)s { (void)s; return r; }
@end

/* a window's own pixels, if kstart has them (kscreen.c, kscreen_pixels) */
static const struct agent_picture *picture_of(uint32_t number, const uint8_t **place)
{
	const struct agent_picture *p = (const void *)((const uint8_t *)head + PICTURES_AT);
	size_t at = (size_t)head[3] << 16, each = (size_t)head[5] << 16;
	if (!at || at + PICTURES * each > memory) return NULL;
	for (int i = 0; i < PICTURES; i++) if (__atomic_load_n(&p[i].number, __ATOMIC_ACQUIRE) == number) {
		*place = (const uint8_t *)head + at + (size_t)i * each;
		return &p[i];
	}
	return NULL;
}

@interface Pieces : NSObject <NSWindowDelegate>
@property (strong) NSMutableDictionary<NSNumber *, Piece *> *all;
@property (strong) NSArray<NSNumber *> *order;	/* Windows', the top one first */
@property (strong) NSCursor *pointer;
@property uint32_t front;	/* Windows', if it is one of this program's */
@property uint32_t big;		/* the window in full screen, 0: none */
@property (strong) NSWindow *black;	/* behind the full window */
@property (strong) NSData *waiting;	/* a list from before Windows did what we asked, perhaps */
@property double quiet;		/* until then */
@property uint32_t asked;	/* the window we asked to be in front */
@property BOOL placing;		/* we are moving a window, not the user */
@end
@implementation Pieces
/* a place in Windows' pixels as one on the Mac's screen */
- (NSRect)onMac:(NSRect)c
{
	if (zoom) return NSMakeRect(zoom_at.x + (c.origin.x - zoom_from.x) * zoom, zoom_at.y - (c.origin.y - zoom_from.y + c.size.height) * zoom,
		c.size.width * zoom, c.size.height * zoom);
	return NSMakeRect(area.origin.x + c.origin.x / density, NSMaxY(area) - (c.origin.y + c.size.height) / density, c.size.width / density, c.size.height / density);
}
/* Full screen for one window. These are no windows that macOS can make full: it is made as large as the screen
 * allows, in its shape, on black; its menus and the program's other windows keep their places beside it.
 * Windows knows nothing of it. c: where that window is, in Windows' pixels */
- (void)fill:(NSRect)c
{
	NSScreen *screen = self.all[@(self.big)].screen ?: NSScreen.mainScreen;
	NSRect all = screen.frame, room = all;
	if (@available(macOS 12.0, *)) room.size.height -= screen.safeAreaInsets.top;	/* not behind the camera */
	zoom = MIN(room.size.width / c.size.width, room.size.height / c.size.height);
	zoom_from = c.origin;
	zoom_at = NSMakePoint(room.origin.x + (room.size.width - c.size.width * zoom) / 2, NSMaxY(room) - (room.size.height - c.size.height * zoom) / 2);
	[self.black setFrame:all display:YES];
}
- (void)replace
{
	for (Piece *w in self.all.objectEnumerator) {
		ScreenView *v = (ScreenView *)w.contentView;
		[self put:w at:[w frameRectForContentRect:[self onMac:v.piece]]];
		[v sharpness];
	}
}
- (void)put:(Piece *)w at:(NSRect)frame
{
	if (NSEqualRects(w.frame, frame)) return;
	self.placing = YES;
	[w setFrame:frame display:NO];
	self.placing = NO;
}
- (void)moved:(Piece *)w zoom:(uint32_t)zoomed
{
	if (self.placing || !(w.styleMask & NSWindowStyleMaskTitled) || w.miniaturized) return;
	NSRect c = [w contentRectForFrameRect:w.frame];
	struct agent_move m = { ((ScreenView *)w.contentView).number, zoomed,
		(int32_t)lround((c.origin.x - area.origin.x) * density) - (int32_t)w.side, (int32_t)lround((NSMaxY(area) - NSMaxY(c)) * density) - (int32_t)w.top,
		(int32_t)lround(c.size.width * density) + 2 * (int32_t)w.side, (int32_t)lround(c.size.height * density) + (int32_t)(w.top + w.side) };
	if (!zoomed) w.moved = CACurrentMediaTime();
	send_message(AGENT_PLACE_WINDOW, [NSData dataWithBytes:&m length:sizeof m]);
}
- (void)windowDidMove:(NSNotification *)note { [self moved:note.object zoom:0]; }
- (void)windowDidResize:(NSNotification *)note { [self moved:note.object zoom:0]; }
- (BOOL)windowShouldZoom:(NSWindow *)w toFrame:(NSRect)frame { (void)frame; [self moved:(Piece *)w zoom:1]; return NO; }
- (BOOL)windowShouldClose:(NSWindow *)w { send_number(AGENT_CLOSE_WINDOW, ((ScreenView *)w.contentView).number); return NO; }
- (void)behind	/* the black, just behind the full window */
{
	Piece *w = self.big ? self.all[@(self.big)] : nil;
	if (w && w.visible) [self.black orderWindow:NSWindowBelow relativeTo:w.windowNumber];
}
- (void)small
{
	if (!self.big) return;
	self.big = 0;
	zoom = 0;
	[self.black orderOut:nil];
	self.black = nil;
	NSApp.presentationOptions = NSApplicationPresentationDefault;
	[self replace];
}
- (void)bigScreen:(id)from
{
	if (self.big) { [self small]; return; }
	Piece *w = [from isKindOfClass:Piece.class] ? from : (Piece *)NSApp.keyWindow;
	if (![w isKindOfClass:Piece.class]) w = self.front ? self.all[@(self.front)] : nil;
	if (!w || w.tip || (w.styleMask & NSWindowStyleMaskTitled)) return;	/* the green button zooms such a one */
	self.big = ((ScreenView *)w.contentView).number;
	self.black = [[NSWindow alloc] initWithContentRect:NSZeroRect styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
	self.black.releasedWhenClosed = NO;
	self.black.backgroundColor = NSColor.blackColor;
	self.black.animationBehavior = NSWindowAnimationBehaviorNone;
	NSApp.presentationOptions = NSApplicationPresentationAutoHideDock | NSApplicationPresentationAutoHideMenuBar;
	[self fill:((ScreenView *)w.contentView).piece];
	[self replace];
	[self behind];
	fprintf(stderr, "lxview: full screen: %gx%g pixels of Windows' as %gx%g points\n", ((ScreenView *)w.contentView).piece.size.width,
		((ScreenView *)w.contentView).piece.size.height, w.frame.size.width, w.frame.size.height);
}
- (void)show	/* the screen changed, or the windows did */
{
	static CGColorSpaceRef space;
	if (!space) space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
	[CATransaction begin];
	CATransaction.disableActions = YES;
	for (Piece *p in self.all.objectEnumerator) {
		ScreenView *v = (ScreenView *)p.contentView;
		const uint8_t *place;
		const struct agent_picture *own = picture_of(v.number, &place);
		BOOL clear = NO;
		size_t w, h;
		NSData *d = own ? [self own:own at:place for:p width:&w height:&h clear:&clear] : [self cut:p width:&w height:&h];
		if (!d) continue;
		size_t left = own ? p.side : 0, above = own ? p.top : 0;	/* a cut of the screen is without them already */
		CGDataProviderRef provider = CGDataProviderCreateWithCFData((__bridge CFDataRef)d);
		CGImageRef image = CGImageCreate(w, h, 8, 32, w * 4, space,
			kCGBitmapByteOrder32Little | (clear ? (CGBitmapInfo)kCGImageAlphaPremultipliedFirst : (CGBitmapInfo)kCGImageAlphaNoneSkipFirst), provider, NULL, false, kCGRenderingIntentDefault);
		if (image && above && w > 2 * left && h > above + left) {
			CGImageRef inside = CGImageCreateWithImageInRect(image, CGRectMake(left, above, w - 2 * left, h - above - left));
			CGImageRelease(image);
			image = inside;
		}
		v.layer.contents = (__bridge id)image;
		if (p.opaque == clear) { p.opaque = !clear; p.backgroundColor = clear ? NSColor.clearColor : NSColor.windowBackgroundColor; }
		if (clear) [p performSelector:@selector(invalidateShadow) withObject:nil afterDelay:0];
		CGImageRelease(image);
		CGDataProviderRelease(provider);
	}
	[CATransaction commit];
}
/* a copy of the window's own pixels; nil: they are as they were. clear: not all of it is there */
- (NSData *)own:(const struct agent_picture *)own at:(const uint8_t *)place for:(Piece *)p width:(size_t *)wide height:(size_t *)high clear:(BOOL *)clear
{
	uint32_t changes = __atomic_load_n(&own->changes, __ATOMIC_ACQUIRE), flags = own->flags, key = own->key & 0xFFFFFF;
	size_t w = own->w, h = own->h, row = head[4];
	if ((p.own && p.changes == changes) || !w || !h || w * 4 > row || head[6] + h * row > (size_t)head[5] << 16) return nil;
	const uint8_t *from = place + head[6];
	const int32_t (*shape)[4] = (const void *)place;
	uint32_t shapes = (flags & PICTURE_SHAPED) ? MIN(own->shapes, PICTURE_SHAPES) : 0;
	if (shapes == 1 && shape[0][0] <= 0 && shape[0][1] <= 0 && shape[0][2] >= (int32_t)w && shape[0][3] >= (int32_t)h) { shapes = 0; flags &= ~PICTURE_SHAPED; }
	*clear = (flags & (PICTURE_KEY | PICTURE_PIXELS | PICTURE_SHAPED)) != 0;
	*wide = w;
	*high = h;
	NSMutableData *d = [NSMutableData dataWithLength:w * h * 4];
	uint32_t *to = d.mutableBytes;
	if (!to) return nil;
	int32_t whole[1][4] = { { 0, 0, (int32_t)w, (int32_t)h } };
	if (!(flags & PICTURE_SHAPED)) { shape = whole; shapes = 1; }
	for (uint32_t i = 0; i < shapes; i++) {
		size_t l = (size_t)MAX(0, shape[i][0]), r = (size_t)MIN((int32_t)w, MAX(0, shape[i][2]));
		for (int32_t y = MAX(0, shape[i][1]); y < MIN((int32_t)h, shape[i][3]) && l < r; y++) {
			const uint32_t *in = (const void *)(from + (size_t)y * row);
			uint32_t *out = to + (size_t)y * w;
			if (!*clear || ((flags & PICTURE_PIXELS) && !(flags & PICTURE_KEY))) memcpy(out + l, in + l, (r - l) * 4);
			else for (size_t x = l; x < r; x++) out[x] = (flags & PICTURE_KEY) && (in[x] & 0xFFFFFF) == key ? 0 : in[x] | 0xFF000000;
		}
	}
	p.own = YES;
	p.changes = changes;
	p.shown = nil;
	p.alphaValue = (flags & PICTURE_ALPHA) ? own->alpha / 255.0 : 1;
	return d;
}
/* its part of the screen: before lxagent gives windows' own pixels, or there are too many windows */
- (NSData *)cut:(Piece *)p width:(size_t *)wide height:(size_t *)high
{
	NSRect c = ((ScreenView *)p.contentView).piece, on = NSIntersectionRect(c, NSMakeRect(0, 0, width, height));
	size_t w = (size_t)c.size.width, h = (size_t)c.size.height, row = (size_t)on.size.width * 4;
	if (p.own || head[1] != width || head[2] != height || p.miniaturized || !w || !h || w > 32768 || h > 32768) return nil;
	size_t from = ((size_t)on.origin.y * width + (size_t)on.origin.x) * 4;
	size_t to = ((size_t)(on.origin.y - c.origin.y) * w + (size_t)(on.origin.x - c.origin.x)) * 4;
	size_t rows = (size_t)on.size.height, y = 0;
	*wide = w;
	*high = h;
	if (p.shown.length == w * h * 4) {	/* only what changed costs the Mac's compositor anything */
		const uint8_t *old = p.shown.bytes;
		while (y < rows && !memcmp(old + to + y * w * 4, pixels + from + y * width * 4, row)) y++;
		if (y == rows) return nil;
	}
	NSMutableData *d = [NSMutableData dataWithLength:w * h * 4];	/* a copy: the screen keeps changing */
	if (!d) return nil;
	for (y = 0; y < rows; y++) memcpy((uint8_t *)d.mutableBytes + to + y * w * 4, pixels + from + y * width * 4, row);
	p.shown = d;
	return d;
}
/* we told Windows something: a list from before that would undo it here */
- (void)ask:(uint32_t)n { self.asked = n; self.quiet = CACurrentMediaTime() + (n ? 0.5 : 0.3); }
- (void)later
{
	NSData *d = self.waiting;
	self.waiting = nil;
	if (d) [self take:d];
}
- (void)take:(NSData *)d
{
	const struct agent_window *list = d.bytes;
	NSUInteger n = d.length / sizeof *list;
	uint32_t front = 0;
	for (NSUInteger i = 0; i < n; i++) if (list[i].is & 1) front = list[i].number;
	double left = self.quiet - CACurrentMediaTime();
	if (left > 0 && !(self.asked && front == self.asked)) {
		if (!self.waiting) [self performSelector:@selector(later) withObject:nil afterDelay:left + 0.01 inModes:@[ NSRunLoopCommonModes ]];
		self.waiting = d;
		return;
	}
	self.quiet = 0;
	self.waiting = nil;
	[NSObject cancelPreviousPerformRequestsWithTarget:self selector:@selector(later) object:nil];
	self.front = front;
	if (self.big) {	/* the full window's new place and size first: the others go by it */
		const struct agent_window *a = NULL;
		for (NSUInteger i = 0; i < n; i++) if (list[i].number == self.big && !(list[i].is & 4)) a = &list[i];
		if (a) [self fill:NSMakeRect(a->x, a->y, a->w, a->h)];
		else [self small];
	}
	NSMutableArray<NSNumber *> *order = [NSMutableArray new];
	for (NSUInteger i = 0; i < n; i++) {
		const struct agent_window *a = &list[i];
		NSNumber *key = @(a->number);
		Piece *w = self.all[key];
		BOOL small = (a->is & 4) != 0;
		if (small && !w) continue;	/* it is seen for the first time when it is restored */
		[order addObject:key];
		if (small) {
			if (!w.minimised) { w.minimised = YES; [w miniaturize:nil]; }
			continue;
		}
		uint32_t top = self.big ? 0 : (a->is >> 8) & 0xFF, side = top ? (a->is >> 16) & 0xFF : 0;
		NSRect c = NSMakeRect(a->x + (int)side, a->y + (int)top, a->w - 2 * (int)side, a->h - (int)(top + side));
		if (top && (c.size.width < 1 || c.size.height < 1)) { top = side = 0; c = NSMakeRect(a->x, a->y, a->w, a->h); }
		NSRect at = [self onMac:c];
		if (w && !self.big && (w.top != top || w.side != side)) {	/* it has a title bar now, or no longer: another window */
			[w orderOut:nil];
			w.delegate = nil;
			[self.all removeObjectForKey:key];
			w = nil;
		}
		if (!w) {
			NSWindowStyleMask style = top ? NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | ((a->is & 8) ? NSWindowStyleMaskResizable : 0) : NSWindowStyleMaskBorderless;
			w = [[Piece alloc] initWithContentRect:at styleMask:style | NSWindowStyleMaskMiniaturizable backing:NSBackingStoreBuffered defer:NO];
			w.top = top;
			w.side = side;
			if (top) w.collectionBehavior = NSWindowCollectionBehaviorFullScreenNone;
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
			[v sharpness];
			[w makeFirstResponder:v];
			self.all[key] = w;
		}
		if (w.minimised) { w.minimised = NO; [w deminiaturize:nil]; }
		NSString *t = [NSString stringWithCharacters:a->title length:wcslen16(a->title, 64)];
		if (![w.title isEqualToString:t]) { w.title = t; if (!w.tip && t.length) [NSApp changeWindowsItem:w title:t filename:NO]; }
		((ScreenView *)w.contentView).piece = w.top ? c : NSMakeRect(a->x, a->y, a->w, a->h);
		/* not from under the user's hand: what Windows says while a window is dragged is older than where it is */
		if (!w.inLiveResize && CACurrentMediaTime() - w.moved > 0.6) [self put:w at:[w frameRectForContentRect:at]];
	}
	for (NSNumber *key in self.all.allKeys) if (![order containsObject:key]) { [self.all[key] orderOut:nil]; self.all[key].delegate = nil; [self.all removeObjectForKey:key]; }
	self.order = order;
	[self show];
	[self arrange];
	[self keyboard];
}
/* on the Mac in Windows' order. While another app is in front, only new ones are put on the screen */
- (void)arrange
{
	NSMutableArray<Piece *> *want = [NSMutableArray new], *have = [NSMutableArray new];
	for (NSNumber *key in self.order) if (!self.all[key].miniaturized && !self.all[key].minimised) [want addObject:self.all[key]];
	for (NSWindow *w in NSApp.orderedWindows) if ([want containsObject:(Piece *)w] && w.visible) [have addObject:(Piece *)w];
	if ([want isEqual:have]) { [self behind]; return; }
	Piece *above = nil;
	for (Piece *w in want) {
		BOOL new = !w.visible;
		if (new || NSApp.active) {
			if (above) [w orderWindow:NSWindowBelow relativeTo:above.windowNumber]; else [w orderFront:nil];
		}
		if (new) {
			uint32_t n[2] = { ((ScreenView *)w.contentView).number, (uint32_t)w.windowNumber };
			send_message(VIEW_MADE, [NSData dataWithBytes:n length:8]);
		}
		above = w;
	}
	[self behind];
}
- (void)keyboard	/* to the window that has it in Windows */
{
	Piece *w = self.front ? self.all[@(self.front)] : nil;
	if (w && NSApp.active && !w.keyWindow && !w.miniaturized) [w makeKeyWindow];
}
- (void)tell:(uint32_t)n { [self ask:n]; send_number(VIEW_FRONT, n); }
- (void)activated	/* a click on one of the windows, or the Dock or Cmd-Tab: then all of them are in front of other programs' */
{
	Piece *w = (Piece *)NSApp.keyWindow;
	if ([w isKindOfClass:Piece.class]) send_number(VIEW_FRONT, ((ScreenView *)w.contentView).number);
	else [self keyboard];
}
- (void)windowDidBecomeKey:(NSNotification *)note	/* by a click Windows sees too, or from the Dock, the Window menu, Mission Control */
{
	uint32_t n = ((ScreenView *)((NSWindow *)note.object).contentView).number;
	if (n != self.front) [self tell:n];
}
- (void)windowDidMiniaturize:(NSNotification *)note
{
	Piece *w = note.object;
	if (w.minimised) return;
	w.minimised = YES;
	[self ask:0];
	send_number(AGENT_SMALL, ((ScreenView *)w.contentView).number);
}
- (void)windowDidDeminiaturize:(NSNotification *)note
{
	Piece *w = note.object;
	if (!w.minimised) return;
	w.minimised = NO;
	[self tell:((ScreenView *)w.contentView).number];
}
- (void)windowDidResignKey:(NSNotification *)note { (void)note; release_keys(); }
- (void)setCursor:(NSCursor *)c
{
	self.pointer = c;
	for (Piece *w in self.all.objectEnumerator) { ((ScreenView *)w.contentView).pointer = c; [w invalidateCursorRectsForView:w.contentView]; }
}
@end

static void script(NSString *all, void (^run)(NSString *))
{
	for (NSString *one in [all componentsSeparatedByString:@";"]) {
		NSString *c = [one stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
		if ([c componentsSeparatedByString:@" "].count < 2) continue;
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(c.doubleValue * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ run(c); });
	}
}

static void open_link(NSData *d)
{
	NSURL *u = [NSURL URLWithString:[[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding] ?: @""];
	if ([@[ @"http", @"https" ] containsObject:u.scheme.lowercaseString ?: @""]) [NSWorkspace.sharedWorkspace openURL:u];
}

static void take_place(const struct agent_place *p)
{
	area.origin = NSMakePoint(p->left, p->top - area.size.height);
	whole.x = p->x; whole.y = p->y; whole.w = p->w; whole.h = p->h;
}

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

static NSString *app_name(void) { return (apart ? NSBundle.mainBundle.infoDictionary[@"CFBundleName"] : nil) ?: @"liberoxs"; }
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
	if (apart) [app addItemWithTitle:[@"Quit " stringByAppendingString:name] action:@selector(terminate:) keyEquivalent:@"q"];
	else [app addItemWithTitle:@"Shut Down Windows" action:@selector(shutDown:) keyEquivalent:@"q"];
	[app addItemWithTitle:@"Stop Windows Now" action:@selector(stopNow:) keyEquivalent:@""];
	[view addItemWithTitle:@"Enter Full Screen" action:@selector(toggleFullScreen:) keyEquivalent:@"f"].keyEquivalentModifierMask =
		NSEventModifierFlagCommand | NSEventModifierFlagControl;
	if (apart) [window addItemWithTitle:@"Full Screen" action:NSSelectorFromString(@"bigScreen:") keyEquivalent:@"f"].keyEquivalentModifierMask =
		NSEventModifierFlagCommand | NSEventModifierFlagControl;
	[window addItemWithTitle:@"Minimize" action:apart ? @selector(miniaturize:) : @selector(performMiniaturize:) keyEquivalent:@"m"];
	if (!apart) [window addItemWithTitle:@"Zoom" action:@selector(performZoom:) keyEquivalent:@""];
	for (NSMenu *m in apart ? @[ app, window ] : @[ app, view, window ]) [bar addItemWithTitle:@"" action:NULL keyEquivalent:@""].submenu = m;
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
		self.pieces = [Pieces new];
		self.pieces.all = [NSMutableDictionary new];
	} else [self oneWindow];
	[self menus];
	[self.window makeKeyAndOrderFront:nil];
	if (!apart) [NSApp activateIgnoringOtherApps:YES];	/* else when it is told to */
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
		if (n <= 0) { self.closing = YES; [NSApp terminate:nil]; return; }
		[self.in appendBytes:b length:(NSUInteger)n];
		[self take];
	});
	dispatch_resume(gone);
	self.gone = gone;	/* kept while the app runs */
	if (apart) return;	/* the rest is Hub's */
	if (getenv("LIBEROXS_VIEW_SCRIPT")) script(@(getenv("LIBEROXS_VIEW_SCRIPT")), ^(NSString *one) { [self run:one]; });
	send_layout();
	[NSDistributedNotificationCenter.defaultCenter addObserverForName:(__bridge NSString *)kTISNotifySelectedKeyboardInputSourceChanged
		object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *n) { (void)n; send_layout(); }];
}

- (void)take { records(self.in, ^(input_event e, NSData *d) { if (e.kind == 4) [self message:e.code data:d]; }); }

- (void)message:(uint32_t)type data:(NSData *)d
{
	if (type == AGENT_TEXT || type == AGENT_PICTURE || type == AGENT_FILES) to_board(type, d);
	else if (type == AGENT_LINK) open_link(d);
	else if (type == AGENT_HELLO) {
		if (apart) return;
		if (!self.follows) {
			self.follows = YES;
			self.window.contentResizeIncrements = NSMakeSize(1, 1);	/* any shape */
			self.window.contentMinSize = NSMakeSize(640, 480);
		}
		[self askSize];
	} else if (type == VIEW_POINTER) [self pointer:d];
	else if (type == AGENT_WINDOWS && apart) [self.pieces take:d];
	else if (type == VIEW_PLACE && d.length == sizeof(struct agent_place)) take_place(d.bytes);
	else if (type == VIEW_YIELD && d.length == 4) {
		NSRunningApplication *other = [NSRunningApplication runningApplicationWithProcessIdentifier:*(const pid_t *)d.bytes];
		if (other) [NSApp yieldActivationToApplication:other];
		send_message(VIEW_YIELD, d);
	} else if (type == VIEW_RAISE) { [NSApp activateIgnoringOtherApps:YES]; [self.pieces keyboard]; }
	else if (type == VIEW_SCRIPT) [self run:[[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding]];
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

- (void)run:(NSString *)one
{
			NSArray<NSString *> *w = [one componentsSeparatedByString:@" "];
			if ([w[1] isEqual:@"windows"] && w.count == 3) {	/* each window: where it is, and its picture in FOLDER */
				for (NSNumber *key in self.pieces.order) {
					Piece *p = self.pieces.all[key];
					ScreenView *v = (ScreenView *)p.contentView;
					NSRect f = p.frame, c = v.piece;
					fprintf(stderr, "lxview: %s%s: window %x \"%s\" at %g,%g %gx%g, shows %g,%g %gx%g, key %d, seen %d, minimised %d, number %ld, own %d, opaque %d, alpha %g\n", app_name().UTF8String, NSApp.active ? " (active)" : "", key.unsignedIntValue, p.title.UTF8String,
						f.origin.x, f.origin.y, f.size.width, f.size.height, c.origin.x, c.origin.y, c.size.width, c.size.height, p.keyWindow, p.visible, p.miniaturized, (long)p.windowNumber, p.own, p.opaque, p.alphaValue);
					CGImageRef i = (__bridge CGImageRef)v.layer.contents;
					if (i) [[[[NSBitmapImageRep alloc] initWithCGImage:i] representationUsingType:NSBitmapImageFileTypePNG properties:@{}] writeToFile:[NSString stringWithFormat:@"%@/%x.png", w[2], key.unsignedIntValue] atomically:NO];
				}
			}
			else if ([w[1] isEqual:@"click"] && w.count == 4 && apart) {	/* at X Y in its window, in points */
				ScreenView *v = (ScreenView *)self.pieces.all.objectEnumerator.nextObject.contentView;
				for (uint16_t b = 0; b < 3; b++) [v move:NSMakePoint(w[2].doubleValue, w[3].doubleValue) buttons:b];	/* there, down, up */
			}
			/* the Mac title bar's: drag it (shift DX DY), its green and red buttons */
			else if ([w[1] isEqual:@"shift"] && w.count == 4) { for (Piece *p in self.pieces.all.objectEnumerator) if (!p.tip)
				[p setFrameOrigin:NSMakePoint(p.frame.origin.x + w[2].doubleValue, p.frame.origin.y + w[3].doubleValue)]; }
			else if ([w[1] isEqual:@"zoom"]) { for (Piece *p in self.pieces.all.objectEnumerator) if (!p.tip) [p performZoom:nil]; }
			else if ([w[1] isEqual:@"closebox"]) { for (Piece *p in self.pieces.all.objectEnumerator) if (!p.tip) [p performClose:nil]; }
			else if ([w[1] isEqual:@"restore"]) { for (Piece *p in self.pieces.all.objectEnumerator) if (p.miniaturized) [p deminiaturize:nil]; }	/* as from the Dock */
			else if ([w[1] isEqual:@"minimise"]) [NSApp.keyWindow miniaturize:nil];
			else if ([w[1] isEqual:@"quit"] && [one hasSuffix:app_name()]) [NSApp terminate:nil];
			else if ([w[1] isEqual:@"key"] && w.count == 3) { for (Piece *p in self.pieces.all.objectEnumerator) if ([p.title isEqual:w[2]]) {	/* as from the Window menu */
				[p makeKeyAndOrderFront:nil];
				if (!NSApp.active) [self.pieces tell:((ScreenView *)p.contentView).number];	/* the Mac may be locked: at least what follows from it */
			} }
			else if ([w[1] isEqual:@"size"] && w.count == 4) [self.window setContentSize:NSMakeSize(w[2].doubleValue, w[3].doubleValue)];
			else if ([w[1] isEqual:@"full"] && apart) [self.pieces bigScreen:nil];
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
- (void)stopNow:(id)sender { (void)sender; if (apart) send_event((input_event){ .kind = 3 }); else [NSApp terminate:nil]; }
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)app
{
	(void)app;
	/* a program closes its windows, asks about what is not saved, and Hub ends this app after the last one; not when the user logs out */
	if (!apart || self.closing || [NSAppleEventManager.sharedAppleEventManager.currentAppleEvent attributeDescriptorForKeyword:kAEQuitReason]) return NSTerminateNow;
	send_number(AGENT_CLOSE, mine);
	return NSTerminateCancel;
}

- (void)application:(NSApplication *)app openURLs:(NSArray<NSURL *> *)urls { (void)app; send_paths(AGENT_OPEN, urls); }
- (void)applicationDidBecomeActive:(NSNotification *)note { (void)note; look_at_board(); if (apart) { send_number(VIEW_ACTIVE, 1); [self.pieces activated]; } }
- (void)applicationDidResignActive:(NSNotification *)note { (void)note; if (apart) send_number(VIEW_ACTIVE, 0); if (awaited) send_message(AGENT_WANT, NSData.data); }
- (void)windowDidResignKey:(NSNotification *)note { (void)note; release_keys(); }
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)app { (void)app; return !apart; }
@end

/* ---- an app of the Mac's for each program ----
 * This process then has no window and is not in the Dock. For each program with windows it makes an app with the program's
 * name and icon (~/.liberoxs/programs), a copy of this one, and starts it with a socket of its own: what comes from kstart goes to the
 * app it is for, what the apps send goes to kstart. The clipboard, web addresses and the keyboard's layout stay here. */
@interface Program : NSObject
@property uint32_t number;
@property (strong) NSString *app;	/* what to start */
@property pid_t pid;
@property int fd;			/* -1: it does not run */
@property int ends;			/* how often it ended by itself */
@property (strong) dispatch_source_t from;
@property (strong) dispatch_queue_t to;
@property (strong) NSMutableData *in;
@property NSUInteger windows;
@property (strong) NSMutableDictionary<NSNumber *, NSNumber *> *numbers;	/* the Mac's of each window: Windows' */
@end
@implementation Program
- (void)send:(uint32_t)type data:(NSData *)d	/* never wait for an app here */
{
	int fd = self.fd;
	if (fd < 0) return;
	dispatch_async(self.to, ^{
		input_event e = { .kind = 4, .code = (uint16_t)type, .x = (int32_t)d.length };
		send_bytes_to(fd, &e, sizeof e);
		send_bytes_to(fd, d.bytes, d.length);
	});
}
@end

/* an icon of this many pixels to draw on, 1024 wide: the ground of liberoxs' own and of every program's, in the shape of the Mac's icons */
static NSBitmapImageRep *icon_body(int px)
{
	NSBitmapImageRep *r = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL pixelsWide:px pixelsHigh:px bitsPerSample:8
		samplesPerPixel:4 hasAlpha:YES isPlanar:NO colorSpaceName:NSDeviceRGBColorSpace bytesPerRow:0 bitsPerPixel:0];
	NSGraphicsContext.currentContext = [NSGraphicsContext graphicsContextWithBitmapImageRep:r];
	NSAffineTransform *t = [NSAffineTransform transform];
	[t scaleBy:px / 1024.0];
	[t concat];
	NSBezierPath *body = [NSBezierPath bezierPathWithRoundedRect:NSMakeRect(100, 100, 824, 824) xRadius:185 yRadius:185];
	[[[NSGradient alloc] initWithStartingColor:[NSColor colorWithSRGBRed:.05 green:.30 blue:.42 alpha:1]
		endingColor:[NSColor colorWithSRGBRed:.16 green:.62 blue:.66 alpha:1]] drawInBezierPath:body angle:90];
	return r;
}

/* the program's icon on liberoxs' ground: one sees that it is not an app of the Mac's own */
static BOOL write_icns(const uint8_t *p, uint32_t side, NSString *file)
{
	CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
	NSMutableData *d = [NSMutableData dataWithBytes:p length:(size_t)side * side * 4];
	CGContextRef c = CGBitmapContextCreate(d.mutableBytes, side, side, 8, side * 4, space, kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst);
	CGImageRef image = c ? CGBitmapContextCreateImage(c) : NULL;
	static const int sizes[] = { 16, 32, 128, 256, 512, 1024 };
	CGImageDestinationRef to = CGImageDestinationCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:file], CFSTR("com.apple.icns"), 6, NULL);
	for (int i = 0; image && to && i < 6; i++) {
		[NSGraphicsContext saveGraphicsState];
		NSBitmapImageRep *r = icon_body(sizes[i]);
		CGContextRef on = NSGraphicsContext.currentContext.CGContext;
		CGContextSetInterpolationQuality(on, kCGInterpolationHigh);
		CGContextSetShadowWithColor(on, CGSizeMake(0, -sizes[i] / 128.0), sizes[i] / 48.0, [NSColor colorWithWhite:0 alpha:.35].CGColor);
		CGContextDrawImage(on, CGRectMake(222, 222, 580, 580), image);
		CGImageDestinationAddImage(to, r.CGImage, NULL);
		[NSGraphicsContext restoreGraphicsState];
	}
	BOOL good = image && to && CGImageDestinationFinalize(to);
	if (to) CFRelease(to);
	if (image) CGImageRelease(image);
	if (c) CGContextRelease(c);
	CGColorSpaceRelease(space);
	return good;
}

static uint64_t hash_of(NSData *d)
{
	uint64_t hash = 0xcbf29ce484222325;
	for (size_t i = 0; i < d.length; i++) hash = (hash ^ ((const uint8_t *)d.bytes)[i]) * 0x100000001b3;
	return hash;
}

static int run_quietly(const char *const *argv)
{
	posix_spawn_file_actions_t quiet;
	posix_spawn_file_actions_init(&quiet);
	posix_spawn_file_actions_addopen(&quiet, 2, "/dev/null", O_WRONLY, 0);
	pid_t pid;
	int status = -1;
	if (!posix_spawn(&pid, argv[0], &quiet, NULL, (char **)argv, environ)) waitpid(pid, &status, 0);
	posix_spawn_file_actions_destroy(&quiet);
	return status;
}

/* the app for a program: made once, kept in a folder named after what is in it. nil: this one has to do */
static NSString *make_app(NSData *d)
{
	const struct agent_program *p = d.bytes;
	NSFileManager *fm = NSFileManager.defaultManager;
	NSMutableCharacterSet *bad = [NSMutableCharacterSet characterSetWithCharactersInString:@"/:\\"];
	[bad formUnionWithCharacterSet:NSCharacterSet.controlCharacterSet];
	[bad formUnionWithCharacterSet:NSCharacterSet.illegalCharacterSet];
	NSString *name = [[[NSString stringWithCharacters:p->name length:wcslen16(p->name, 64)] componentsSeparatedByCharactersInSet:bad] componentsJoinedByString:@" "];
	name = [name stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@" ."]];
	if (!name.length) name = @"Windows";
	size_t bytes = sizeof *p + (size_t)p->side * p->side * 4;
	NSString *file = [[NSString alloc] initWithBytes:(const uint8_t *)p + bytes length:(d.length - bytes) & ~(size_t)1 encoding:NSUTF16LittleEndianStringEncoding] ?: @"";
	const char *starter = getenv("LIBEROXS_STARTER"), *disk = getenv("LIBEROXS_DISK"), *env = getenv("LIBEROXS_NAME");
	BOOL ours = [file.lowercaseString hasSuffix:@"\\lxagent.exe"];	/* it says that a program could not start */
	if (ours) name = @"liberoxs";
	BOOL starts = starter && disk && file.length && !ours;	/* a click on it later can start it */
	NSString *look = [NSString stringWithFormat:@"%016llx", hash_of([d subdataWithRange:NSMakeRange(4, bytes - 4)])];	/* all but its number */
	uint64_t hash = hash_of(starts ? [[NSString stringWithFormat:@"%s\n%s\n%@", starter, disk, file.lowercaseString] dataUsingEncoding:NSUTF8StringEncoding]
		: [d subdataWithRange:NSMakeRange(4, bytes - 4)]);
	NSString *own = NSBundle.mainBundle.bundlePath, *me = NSBundle.mainBundle.executablePath;
	/* the user's apps are kept with their Windows (tools/liberoxs); a kstart run by hand keeps them beside this one */
	const char *user = getenv("LIBEROXS_HOME");
	NSString *home = user ? @(user) : own.stringByDeletingLastPathComponent;
	NSString *id = [NSString stringWithFormat:@"%016llx", hash], *dir = [NSString stringWithFormat:@"%@/programs/%@", home, id];
	NSString *app = [NSString stringWithFormat:@"%@/%@.app", dir, name], *exe = [app stringByAppendingString:@"/Contents/MacOS/liberoxs"];
	if (starts) for (NSString *one in [fm contentsOfDirectoryAtPath:dir error:nil]) if ([one hasSuffix:@".app"]) {
		/* it is where the Dock knows it, whatever the program calls itself since */
		app = [NSString stringWithFormat:@"%@/%@", dir, one];
		exe = [app stringByAppendingString:@"/Contents/MacOS/liberoxs"];
		NSString *list = [app stringByAppendingString:@"/Contents/Info.plist"];
		NSMutableDictionary *was = [NSMutableDictionary dictionaryWithContentsOfFile:list];
		if (![fm isExecutableFileAtPath:exe]) { [fm removeItemAtPath:dir error:nil]; app = [NSString stringWithFormat:@"%@/%@.app", dir, name]; exe = [app stringByAppendingString:@"/Contents/MacOS/liberoxs"]; break; }
		if (![was[@"LiberoxsLook"] isEqual:look]) {	/* a newer version of it */
			if (p->side) write_icns(p->icon, p->side, [app stringByAppendingString:@"/Contents/Resources/icon.icns"]);
			was[@"CFBundleName"] = was[@"CFBundleDisplayName"] = name;
			was[@"LiberoxsLook"] = look;
			[was writeToURL:[NSURL fileURLWithPath:list] error:nil];
			run_quietly((const char *[]){ "/usr/bin/codesign", "--sign", "-", "--force", app.fileSystemRepresentation, NULL });
		}
		return exe;
	}
	if ([fm isExecutableFileAtPath:exe]) return exe;
	NSString *new = [dir stringByAppendingFormat:@".%d", getpid()], *c = [NSString stringWithFormat:@"%@/%@.app/Contents", new, name];
	[fm createDirectoryAtPath:[c stringByAppendingString:@"/MacOS"] withIntermediateDirectories:YES attributes:nil error:nil];
	[fm createDirectoryAtPath:[c stringByAppendingString:@"/Resources"] withIntermediateDirectories:YES attributes:nil error:nil];
	NSString *icon = [c stringByAppendingString:@"/Resources/icon.icns"];
	if (!p->side || !write_icns(p->icon, p->side, icon))
		[fm copyItemAtPath:[own stringByAppendingString:@"/Contents/Resources/liberoxs.icns"] toPath:icon error:nil];
	NSMutableDictionary *info = [@{ @"CFBundleName": name, @"CFBundleDisplayName": name, @"CFBundleExecutable": @"liberoxs", @"CFBundleIconFile": @"icon",
		@"CFBundleIdentifier": [@"io.github.haydencheers.liberoxs.program." stringByAppendingString:id], @"CFBundlePackageType": @"APPL",
		@"CFBundleInfoDictionaryVersion": @"6.0", @"NSHighResolutionCapable": @YES, @"NSHumanReadableCopyright": @"A Windows program, run by liberoxs.",
		@"NSMicrophoneUsageDescription": @"Windows programs that record are given what the Mac’s microphone hears." } mutableCopy];
	if (starts) {
		info[@"LiberoxsStarter"] = @(starter);
		info[@"LiberoxsDisk"] = @(disk);
		info[@"LiberoxsEnvironment"] = env ? @(env) : @"";
		info[@"LiberoxsProgram"] = file;
		info[@"LiberoxsLook"] = look;
	}
	NSError *e;
	if (![info writeToURL:[NSURL fileURLWithPath:[c stringByAppendingString:@"/Info.plist"]] error:&e] ||
	    ![fm copyItemAtPath:me toPath:[c stringByAppendingString:@"/MacOS/liberoxs"] error:&e]) {
		fprintf(stderr, "lxview: no app for %s: %s\n", name.UTF8String, e.localizedDescription.UTF8String);
		return nil;
	}
	run_quietly((const char *[]){ "/usr/bin/codesign", "--sign", "-", "--force", c.stringByDeletingLastPathComponent.fileSystemRepresentation, NULL });
	if (rename(new.fileSystemRepresentation, dir.fileSystemRepresentation)) [fm removeItemAtPath:new error:nil];	/* another liberoxs was faster */
	return [fm isExecutableFileAtPath:exe] ? exe : nil;
}

/* ---- a click on such an app in the Dock ----
 * macOS starts it without arguments. It asks tools/liberoxs for its program: that starts Windows, or has the one that runs start it.
 * The Hub there then finds this process waiting (at a socket named after the app's folder) and gives it what it would have
 * started another one with: this is the program's app from then on, and the Dock has one icon for it. */
struct meeting { uint64_t memory; double density, left, top; uint32_t number, zero; };

static BOOL meeting_place(NSString *bundle, struct sockaddr_un *a)
{
	char dir[256];
	if (!confstr(_CS_DARWIN_USER_TEMP_DIR, dir, sizeof dir)) return NO;	/* the user's own; the same for all their programs */
	*a = (struct sockaddr_un){ .sun_family = AF_UNIX };
	return snprintf(a->sun_path, sizeof a->sun_path, "%sliberoxs-%s", dir, bundle.stringByDeletingLastPathComponent.lastPathComponent.UTF8String) < (int)sizeof a->sun_path;
}

/* the app of this program that waits, if one does: its process */
static pid_t meet(NSString *bundle, const struct meeting *m, int fd)
{
	struct sockaddr_un a;
	pid_t pid = 0;
	socklen_t n = sizeof pid;
	int s = socket(AF_UNIX, SOCK_STREAM, 0), on = 1;
	if (s < 0 || !meeting_place(bundle, &a) || connect(s, (struct sockaddr *)&a, sizeof a)) { if (s >= 0) close(s); return 0; }
	setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
	union { struct cmsghdr h; char room[CMSG_SPACE(2 * sizeof(int))]; } c = { .h = { .cmsg_len = CMSG_LEN(2 * sizeof(int)), .cmsg_level = SOL_SOCKET, .cmsg_type = SCM_RIGHTS } };
	memcpy(CMSG_DATA(&c.h), (int[]){ memory_fd, fd }, 2 * sizeof(int));
	struct iovec v = { (void *)m, sizeof *m };
	struct msghdr h = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = &c, .msg_controllen = sizeof c };
	if (getsockopt(s, SOL_LOCAL, LOCAL_PEERPID, &pid, &n) || sendmsg(s, &h, 0) != sizeof *m) pid = 0;
	char taken;
	struct timeval most = { .tv_sec = 2 };	/* it may have just ended */
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &most, sizeof most);
	if (pid && read(s, &taken, 1) != 1) pid = 0;
	close(s);
	return pid;
}

static BOOL take_screen(int fd, size_t bytes, double left, double top)
{
	memory_fd = fd;
	memory = bytes;
	head = mmap(NULL, memory, PROT_READ, MAP_SHARED, fd, 0);
	if (head == MAP_FAILED || !(width = head[1]) || !(height = head[2]) || HEADER + width * height * 4 > memory) return NO;
	pixels = (const uint8_t *)head + HEADER;
	area = NSMakeRect(left, top - height / density, width / density, height / density);
	return YES;
}

@interface Starter : NSObject <NSApplicationDelegate>
@property (strong) NSDictionary *info;
@property (strong) NSString *said;	/* the file with what tools/liberoxs says */
@property (strong) dispatch_source_t come;
@property (strong) NSWindow *window;
@property (strong) Viewer *viewer;	/* what this process is once it has its program */
@property int tries;
@end
@implementation Starter
- (void)applicationDidFinishLaunching:(NSNotification *)note
{
	(void)note;
	self.info = NSBundle.mainBundle.infoDictionary;
	self.viewer = [Viewer new];
	[self.viewer menus];
	NSString *env = self.info[@"LiberoxsEnvironment"];
	for (NSRunningApplication *other in [NSRunningApplication runningApplicationsWithBundleIdentifier:NSBundle.mainBundle.bundleIdentifier])
		if (other.processIdentifier != getpid()) {	/* it is open */
			[NSApp yieldActivationToApplication:other];
			[other activateWithOptions:NSApplicationActivateAllWindows];
			exit(0);
		}
	if (![NSFileManager.defaultManager fileExistsAtPath:self.info[@"LiberoxsDisk"]] || ![NSFileManager.defaultManager isExecutableFileAtPath:self.info[@"LiberoxsStarter"]]) {
		[self fail:env.length ? [NSString stringWithFormat:@"Its Windows, “%@”, is not on this Mac any more.", env] : @"Its Windows is not on this Mac any more."];
		return;
	}
	struct sockaddr_un a;
	int s = socket(AF_UNIX, SOCK_STREAM, 0);
	if (!meeting_place(NSBundle.mainBundle.bundlePath, &a)) { [self fail:@"This Mac's folder for temporary files has too long a name."]; return; }
	unlink(a.sun_path);
	if (bind(s, (struct sockaddr *)&a, sizeof a) || listen(s, 4)) { [self fail:@(strerror(errno))]; return; }
	NSString *place = @(a.sun_path);
	self.said = [place stringByAppendingString:@".txt"];
	self.come = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)s, 0, dispatch_get_main_queue());
	dispatch_source_set_event_handler(self.come, ^{
		int c = accept(s, NULL, NULL);
		if (c < 0 || ![self take:c]) { if (c >= 0) close(c); return; }
		close(c);
		dispatch_source_cancel(self.come);
		close(s);
		unlink(place.fileSystemRepresentation);
		[self become];
	});
	dispatch_resume(self.come);
	atexit_b(^{ if (!mine_known) unlink(place.fileSystemRepresentation); });
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 700 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ if (!mine_known && !self.window) [self wait]; });
	[self start];
}

/* a small window that says what goes on */
- (void)wait
{
	NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 320, 76) styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
	w.releasedWhenClosed = NO;
	w.animationBehavior = NSWindowAnimationBehaviorNone;	/* else it stays when it is closed while it appears */
	w.title = app_name();
	NSProgressIndicator *turning = [[NSProgressIndicator alloc] initWithFrame:NSMakeRect(24, 26, 24, 24)];
	turning.style = NSProgressIndicatorStyleSpinning;
	[turning startAnimation:nil];
	NSTextField *text = [NSTextField labelWithString:[NSString stringWithFormat:@"Starting %@…", app_name()]];
	text.lineBreakMode = NSLineBreakByTruncatingTail;
	text.frame = NSMakeRect(62, 28, 240, 20);
	[w.contentView addSubview:turning];
	[w.contentView addSubview:text];
	[w center];
	[w makeKeyAndOrderFront:nil];
	self.window = w;
}

- (void)fail:(NSString *)why
{
	[self.window close];
	if (getenv("LIBEROXS_VIEW_SCRIPT")) { fprintf(stderr, "lxview: %s: could not start: %s\n", app_name().UTF8String, why.UTF8String); exit(1); }	/* a test: nobody reads it */
	NSAlert *a = [NSAlert new];
	a.messageText = [NSString stringWithFormat:@"%@ could not start", app_name()];
	a.informativeText = why;
	[a runModal];
	[NSApp terminate:nil];
}

- (void)start
{
	NSMutableArray<NSString *> *args = [NSMutableArray arrayWithObject:self.info[@"LiberoxsStarter"]];
	NSString *env = self.info[@"LiberoxsEnvironment"];
	if (env.length) [args addObjectsFromArray:@[ @"--env", env ]];
	[args addObjectsFromArray:@[ @"--app", [NSString stringWithFormat:@"\"%@\"", self.info[@"LiberoxsProgram"]] ]];
	const char *argv[8] = { 0 };
	for (NSUInteger i = 0; i < args.count; i++) argv[i] = args[i].UTF8String;
	setenv("LIBEROXS_DOCK", "1", 1);
	posix_spawn_file_actions_t files;
	posix_spawnattr_t how;
	posix_spawn_file_actions_init(&files);
	posix_spawnattr_init(&how);
	posix_spawnattr_setflags(&how, POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETSID);	/* Windows may outlive this app: other programs run in it */
	posix_spawn_file_actions_addopen(&files, 0, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_addopen(&files, 1, self.said.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	posix_spawn_file_actions_adddup2(&files, 1, 2);
	pid_t pid;
	int bad = posix_spawn(&pid, argv[0], &files, &how, (char **)argv, environ);
	posix_spawn_file_actions_destroy(&files);
	posix_spawnattr_destroy(&how);
	if (bad) { [self fail:@(strerror(bad))]; return; }
	dispatch_async(dispatch_get_global_queue(0, 0), ^{
		int status = 0;
		waitpid(pid, &status, 0);
		dispatch_async(dispatch_get_main_queue(), ^{ if (!mine_known) [self ended:WIFEXITED(status) ? WEXITSTATUS(status) : 128]; });
	});
}

- (void)ended:(int)code
{
	if (code == ENDING && self.tries++ < 40) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ [self start]; });
		return;
	}
	if (code == JOINED) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
			if (!mine_known) [self fail:@"It has not opened a window. If the Windows desktop is open, it is there."];
		});
		return;
	}
	NSString *last;
	for (NSString *line in [[NSString stringWithContentsOfFile:self.said encoding:NSUTF8StringEncoding error:nil] componentsSeparatedByString:@"\n"])
		if ([line hasPrefix:@"liberoxs: "]) last = [line substringFromIndex:10];
	if (code && last) [self fail:last];
	else [NSApp terminate:nil];	/* Windows said it itself, or it did what it had to without a window */
}

- (BOOL)take:(int)c
{
	struct meeting m;
	int fds[2];
	union { struct cmsghdr h; char room[CMSG_SPACE(sizeof fds)]; } r;
	struct iovec v = { &m, sizeof m };
	struct msghdr h = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = &r, .msg_controllen = sizeof r };
	struct timeval most = { .tv_sec = 1 };
	setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &most, sizeof most);
	if (recvmsg(c, &h, 0) != sizeof m || h.msg_controllen < CMSG_LEN(sizeof fds) || r.h.cmsg_type != SCM_RIGHTS || r.h.cmsg_len != CMSG_LEN(sizeof fds)) return NO;
	memcpy(fds, CMSG_DATA(&r.h), sizeof fds);
	density = m.density;
	if (!take_screen(fds[0], m.memory, m.left, m.top)) { close(fds[0]); close(fds[1]); return NO; }
	sock = fds[1];
	mine = m.number;
	mine_known = 1;
	return write(c, "", 1) == 1;
}

- (void)become
{
	[self.window close];
	self.window = nil;
	unlink(self.said.fileSystemRepresentation);
	Viewer *v = self.viewer;
	CFBridgingRetain(self);	/* NSApp's delegate is not kept, and this one keeps the next */
	NSApp.delegate = v;
	[v applicationDidFinishLaunching:[NSNotification notificationWithName:NSApplicationDidFinishLaunchingNotification object:NSApp]];
	if (NSApp.active) [v applicationDidBecomeActive:[NSNotification notificationWithName:NSApplicationDidBecomeActiveNotification object:NSApp]];
}
@end

@interface Hub : NSObject <NSApplicationDelegate>
@property (strong) dispatch_source_t gone;
@property (strong) NSMutableData *in;
@property (strong) NSMutableDictionary<NSNumber *, Program *> *programs;
@property (strong) NSData *list, *pointer;	/* the last of each */
@property uint32_t front;
@property uint32_t big;		/* the window in full screen, 0: none */
@property (strong) NSWindow *black;			/* the window in front in Windows */
@property (strong) Program *active;		/* the one in front on the Mac */
@property (strong) Program *turned;		/* whose window that is */
@property (strong) Program *raised;		/* it comes to the front because Windows turned to it, not the user */
@property double raised_at;
@property (strong) Program *wanted;		/* it should be in front, once it has a window */
@property CGDirectDisplayID main;		/* the Mac's screen that is Windows' main one */
@property NSRect next;				/* its room, once Windows has taken the screens */
@property (strong) NSData *asked, *place;	/* the screens told last; struct agent_place */
@end
@implementation Hub
- (void)applicationDidFinishLaunching:(NSNotification *)note
{
	(void)note;
	NSRect v = NSScreen.mainScreen.visibleFrame;
	area = NSMakeRect(v.origin.x, NSMaxY(v) - height / density, width / density, height / density);
	self.main = [NSScreen.mainScreen.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
	[NSApp activateIgnoringOtherApps:YES];
	self.programs = [NSMutableDictionary new];
	self.in = [NSMutableData new];
	self.gone = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, sock, 0, dispatch_get_main_queue());
	dispatch_source_set_event_handler(self.gone, ^{
		static char b[1 << 16];
		ssize_t n = read(sock, b, sizeof b);
		if (n <= 0) { [NSApp terminate:nil]; return; }	/* and the apps with it */
		[self.in appendBytes:b length:(NSUInteger)n];
		records(self.in, ^(input_event e, NSData *d) { if (e.kind == 4) [self message:e.code data:d]; });
	});
	dispatch_resume(self.gone);
	if (getenv("LIBEROXS_VIEW_SCRIPT")) script(@(getenv("LIBEROXS_VIEW_SCRIPT")), ^(NSString *one) {
		for (Program *p in self.programs.objectEnumerator) [p send:VIEW_SCRIPT data:[one dataUsingEncoding:NSUTF8StringEncoding]];
	});
	[self tellScreens];
	send_layout();
	[NSDistributedNotificationCenter.defaultCenter addObserverForName:(__bridge NSString *)kTISNotifySelectedKeyboardInputSourceChanged
		object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *n) { (void)n; send_layout(); }];
}

/* the Mac's screens, for Windows: each one's room beside the menu bar and the Dock. The main one stays the same while it is there */
- (void)tellScreens
{
	struct agent_screens s = { 0 };
	NSScreen *main;
	for (NSScreen *one in NSScreen.screens) if ([one.deviceDescription[@"NSScreenNumber"] unsignedIntValue] == self.main) main = one;
	if (!main) main = NSScreen.screens.firstObject;
	if (!main) return;	/* all are off */
	self.main = [main.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
	NSRect m = main.visibleFrame;
	NSMutableArray<NSScreen *> *all = [NSScreen.screens mutableCopy];
	[all removeObject:main];
	[all insertObject:main atIndex:0];
	for (NSScreen *one in all) {
		if (s.count == 16) break;
		NSRect v = one.visibleFrame;
		s.screen[s.count].id = [one.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
		s.screen[s.count].left = (int32_t)round((v.origin.x - m.origin.x) * density);
		s.screen[s.count].top = (int32_t)round((NSMaxY(m) - NSMaxY(v)) * density);
		s.screen[s.count].right = s.screen[s.count].left + (int32_t)(v.size.width * density);
		s.screen[s.count].bottom = s.screen[s.count].top + (int32_t)(v.size.height * density);
		s.count++;
	}
	NSData *d = [NSData dataWithBytes:&s length:sizeof s];
	if ([d isEqual:self.asked] && NSEqualRects(m, self.next)) return;
	self.asked = d;
	self.next = m;
	send_message(AGENT_SCREENS, d);
}
- (void)applicationDidChangeScreenParameters:(NSNotification *)note
{
	(void)note;	/* several come for one change */
	[NSObject cancelPreviousPerformRequestsWithTarget:self selector:@selector(tellScreens) object:nil];
	[self performSelector:@selector(tellScreens) withObject:nil afterDelay:0.5];
}
- (void)takeScreens:(NSData *)d
{
	const struct agent_screens *s = d.bytes;
	if (d.length != sizeof *s || ![d isEqual:self.asked]) return;	/* newer ones are on their way */
	int32_t l = 0, t = 0, r = 0, b = 0;
	for (uint32_t i = 0; i < s->count && i < 16; i++) {
		l = MIN(l, s->screen[i].left); t = MIN(t, s->screen[i].top);
		r = MAX(r, s->screen[i].right); b = MAX(b, s->screen[i].bottom);
	}
	struct agent_place p = { self.next.origin.x, NSMaxY(self.next), l, t, r - l, b - t };
	take_place(&p);
	self.place = [NSData dataWithBytes:&p length:sizeof p];
	if (getenv("LIBEROXS_VIEW_SCRIPT")) fprintf(stderr, "lxview: Windows has the Mac's %u screens: %d,%d %dx%d\n", s->count, l, t, r - l, b - t);
	for (Program *o in self.programs.objectEnumerator) [o send:VIEW_PLACE data:self.place];
}

- (void)message:(uint32_t)type data:(NSData *)d
{
	if (type == AGENT_TEXT || type == AGENT_PICTURE || type == AGENT_FILES) to_board(type, d);
	else if (type == AGENT_LINK) open_link(d);
	else if (type == AGENT_SCREENS) [self takeScreens:d];
	else if (type == VIEW_POINTER) {
		self.pointer = d;
		for (Program *p in self.programs.objectEnumerator) [p send:type data:d];
	} else if (type == AGENT_PROGRAM) {
		const struct agent_program *a = d.bytes;
		if (d.length < sizeof *a || a->side > 1024 || d.length < sizeof *a + (size_t)a->side * a->side * 4) return;
		Program *p = [Program new];
		p.number = a->number;
		p.fd = -1;
		p.app = make_app(d) ?: NSBundle.mainBundle.executablePath;
		self.programs[@(a->number)] = p;
	} else if (type == AGENT_WINDOWS) {
		self.list = d;
		[self share];
	}
}

/* to each app its program's windows */
- (void)share
{
	const struct agent_window *list = self.list.bytes;
	NSUInteger n = self.list.length / sizeof *list;
	uint32_t front = 0;
	Program *first = nil;
	for (NSUInteger i = 0; i < n; i++) if (list[i].is & 1) { front = list[i].number; first = self.programs[@(list[i].program)]; }
	for (Program *p in self.programs.objectEnumerator) {
		NSMutableData *own = [NSMutableData new];
		NSUInteger minimised = 0;
		for (NSUInteger i = 0; i < n; i++) if (list[i].program == p.number) {
			struct agent_window a = list[i];
			if (!getenv("LIBEROXS_MAC_TITLES")) a.is &= 0xFF;	/* a spike: Mac title bars only when asked for */
			[own appendBytes:&a length:sizeof a];
			minimised += (a.is & 4) != 0;
		}
		p.windows = own.length / sizeof *list;
		if (p.windows > minimised && p.fd < 0) [self start:p];
		[p send:AGENT_WINDOWS data:own];
		if (!p.windows && p.fd >= 0)	/* a program may open its next window only after it closed the first */
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{ if (!p.windows) [self end:p]; });
	}
	if (front != self.front) {
		self.front = front;
		self.turned = first;
		if (first) [self raise:first];
	}
}

/* Windows has turned to this program. The Mac does too, if it was at another of Windows' programs: never away from the user's other apps */
- (void)raise:(Program *)p
{
	if (getenv("LIBEROXS_VIEW_SCRIPT")) fprintf(stderr, "lxview: Windows turned to %x of program %u; the Mac is at %d\n", self.front, p.number, self.active ? (int)self.active.number : -1);
	self.wanted = nil;
	if (p == self.active) return;
	if (p.fd < 0 || !p.numbers.count) { self.wanted = p; return; }
	pid_t pid = p.pid;
	/* macOS wants the app in front to give way; before the first program that is this one */
	if (self.active) [self.active send:VIEW_YIELD data:[NSData dataWithBytes:&pid length:4]];
	else if (NSApp.active) {
		NSRunningApplication *other = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
		if (other) [NSApp yieldActivationToApplication:other];
		[self come:p];
	}
}

- (void)come:(Program *)p
{
	self.raised = p;
	self.raised_at = CACurrentMediaTime();
	[p send:VIEW_RAISE data:NSData.data];
}

- (void)start:(Program *)p
{
	int sv[2];
	if (p.ends > 3 || socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) return;
	char a[7][32];
	snprintf(a[0], 32, "%d", memory_fd);
	snprintf(a[1], 32, "%zu", memory);
	snprintf(a[2], 32, "%d", sv[1]);
	snprintf(a[3], 32, "%g", density);
	snprintf(a[4], 32, "%g", area.origin.x);
	snprintf(a[5], 32, "%g", NSMaxY(area));
	snprintf(a[6], 32, "%u", p.number);
	NSString *bundle = p.app.stringByDeletingLastPathComponent.stringByDeletingLastPathComponent.stringByDeletingLastPathComponent;
	struct meeting m = { memory, density, area.origin.x, NSMaxY(area), p.number, 0 };
	pid_t pid = meet(bundle, &m, sv[1]);
	BOOL waited = pid != 0;
	const char *argv[] = { p.app.fileSystemRepresentation, a[0], a[1], a[2], a[3], "program", a[4], a[5], a[6], NULL };
	posix_spawn_file_actions_t files;
	posix_spawnattr_t how;
	posix_spawn_file_actions_init(&files);
	posix_spawnattr_init(&how);
	posix_spawnattr_setflags(&how, POSIX_SPAWN_CLOEXEC_DEFAULT);	/* no other app's socket */
	for (int i = 0; i < 3; i++) posix_spawn_file_actions_addinherit_np(&files, i);
	posix_spawn_file_actions_addinherit_np(&files, memory_fd);
	posix_spawn_file_actions_addinherit_np(&files, sv[1]);
	int bad = waited ? 0 : posix_spawn(&pid, argv[0], &files, &how, (char **)argv, environ);
	posix_spawn_file_actions_destroy(&files);
	posix_spawnattr_destroy(&how);
	close(sv[1]);
	if (bad) { fprintf(stderr, "lxview: %s: %s\n", argv[0], strerror(bad)); close(sv[0]); p.ends = 9; return; }
	int fd = sv[0];
	p.fd = fd;
	p.pid = pid;
	p.in = [NSMutableData new];
	p.numbers = [NSMutableDictionary new];
	p.to = dispatch_queue_create("program", DISPATCH_QUEUE_SERIAL);
	dispatch_source_t from = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, fd, 0, dispatch_get_main_queue());
	dispatch_queue_t to = p.to;
	dispatch_source_set_cancel_handler(from, ^{ dispatch_async(to, ^{ close(fd); }); });
	dispatch_source_set_event_handler(from, ^{
		static char b[1 << 16];
		ssize_t n = read(fd, b, sizeof b);
		if (n <= 0) {
			dispatch_source_cancel(from);
			dispatch_async(dispatch_get_global_queue(0, 0), ^{ if (!waited) waitpid(pid, NULL, 0); });
			if (p.fd != fd) return;
			p.fd = -1;
			if (self.active == p) self.active = nil;
			if (!p.windows) return;
			/* the user made it stop, or it failed: its windows close, and one that asks something is shown again */
			p.ends++;
			send_number(AGENT_CLOSE, p.number);
			[self share];
			return;
		}
		[p.in appendBytes:b length:(NSUInteger)n];
		records(p.in, ^(input_event e, NSData *d) { [self from:p event:e data:d]; });
	});
	dispatch_resume(from);
	p.from = from;
	if (self.pointer) [p send:VIEW_POINTER data:self.pointer];
	if (self.place) [p send:VIEW_PLACE data:self.place];
}

- (void)end:(Program *)p
{
	if (p.fd < 0) return;
	int fd = p.fd;
	dispatch_async(p.to, ^{ shutdown(fd, SHUT_RDWR); });	/* it ends, and so does our reading */
	p.fd = -1;
	if (self.active == p) self.active = nil;
}

- (void)from:(Program *)p event:(input_event)e data:(NSData *)d
{
	const uint32_t *v = d.bytes;
	if (e.kind != 4) send_event(e);
	else if (e.code == VIEW_LOOK) look_at_board();
	else if (e.code == VIEW_ACTIVE && d.length == 4) {
		if (v[0]) {
			self.active = p;
			/* Windows may have turned to yet another one while this came */
			if (self.raised == p && self.turned && self.turned != p) [self raise:self.turned];
			if (self.raised != p) self.raised = nil;
		}
		else {
			if (self.active == p) self.active = nil;
			if (awaited) send_message(AGENT_WANT, NSData.data);
		}
	} else if (e.code == VIEW_MADE && d.length == 8) {
		p.numbers[@(v[1])] = @(v[0]);
		if (self.wanted == p) [self raise:p];
	} else if (e.code == VIEW_FRONT && d.length == 4) {
		uint32_t n = v[0];
		if (self.raised == p && CACurrentMediaTime() - self.raised_at < 0.7) return;	/* our own doing: Windows knows better */
		/* once the Mac has the windows in their new order */
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ [self order:n]; });
	} else if (e.code == VIEW_YIELD && d.length == 4) {
		for (Program *o in self.programs.objectEnumerator) if (o.fd >= 0 && (uint32_t)o.pid == v[0]) [self come:o];
	} else send_message(e.code, d);
}

/* Windows' windows in the order they have on the Mac, this one in front */
- (void)order:(uint32_t)number
{
	NSMutableDictionary<NSNumber *, NSNumber *> *whose = [NSMutableDictionary new];
	for (Program *p in self.programs.objectEnumerator) if (p.fd >= 0) [whose addEntriesFromDictionary:p.numbers];
	const struct agent_window *list = self.list.bytes;
	NSUInteger n = self.list.length / sizeof *list;
	NSMutableArray<NSNumber *> *now = [NSMutableArray new], *want = [NSMutableArray arrayWithObject:@(number)];
	for (NSUInteger i = 0; i < n; i++) if (!(list[i].is & 6)) [now addObject:@(list[i].number)];
	NSArray *all = CFBridgingRelease(CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly, kCGNullWindowID));	/* the top one first */
	for (NSDictionary *w in all) {
		NSNumber *of = whose[w[(__bridge id)kCGWindowNumber]];
		if (of && [now containsObject:of] && ![want containsObject:of]) [want addObject:of];
	}
	if (getenv("LIBEROXS_VIEW_SCRIPT")) fprintf(stderr, "lxview: the Mac turned to %x; Windows is at %x%s\n", number, self.front, [want isEqual:now] ? ", in the same order" : "");
	if (self.front == number && [want isEqual:now]) return;
	NSMutableData *d = [NSMutableData new];
	for (NSNumber *one in want) { uint32_t v = one.unsignedIntValue; [d appendBytes:&v length:4]; }
	send_message(AGENT_FRONT, d);
}
@end

/* the icon: a window on a desk, in the shape of the Mac's icons */
static int draw_icons(const char *folder)
{
	static const int sizes[] = { 16, 32, 64, 128, 256, 512, 1024 };
	for (unsigned n = 0; n < sizeof sizes / sizeof *sizes; n++) {
		int px = sizes[n];
		NSBitmapImageRep *r = icon_body(px);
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
	hub = !strcmp(argv[argc - 1], "windows");
	int program = argc == 9 && !strcmp(argv[5], "program");
	apart = hub || program;
	if (argc > 1 && !strcmp(argv[1], "size")) {
		@autoreleasepool {
			NSSize s = room();
			double w = 0, h = 0;
			for (NSScreen *one in NSScreen.screens) { w = MAX(w, one.frame.size.width); h = MAX(h, one.frame.size.height); }
			NSRect all = NSZeroRect;
			for (NSScreen *one in NSScreen.screens) all = NSUnionRect(all, one.visibleFrame);
			printf("%d %d %d %d %d %d %d\n", (int)s.width, (int)s.height, (int)round(NSScreen.mainScreen.backingScaleFactor), (int)w, (int)h, (int)all.size.width, (int)all.size.height);
		}
		return 0;
	}
	if (argc == 3 && !strcmp(argv[1], "icon")) { @autoreleasepool { return draw_icons(argv[2]); } }
	if (argc == 1) @autoreleasepool {
		if (NSBundle.mainBundle.infoDictionary[@"LiberoxsStarter"]) {
			signal(SIGPIPE, SIG_IGN);
			apart = 1;
			seen = -1;
			[NSApplication sharedApplication].activationPolicy = NSApplicationActivationPolicyRegular;
			Starter *one = [Starter new];
			NSApp.delegate = one;
			[NSApp run];
			return 0;
		}
	}
	if (!program && argc != 5 + full + hub) {
		fprintf(stderr, "usage: lxview <memory fd> <its bytes> <socket fd> <pixels in a point> [full | windows]\n");
		return 2;
	}
	sock = atoi(argv[3]);
	density = MAX(1, atof(argv[4]));
	if (!take_screen(atoi(argv[1]), strtoul(argv[2], NULL, 10), program ? atof(argv[6]) : 0, program ? atof(argv[7]) : 0)) {
		perror("lxview: the screen memory");
		return 1;
	}
	if (program) mine = (uint32_t)strtoul(argv[8], NULL, 10);
	signal(SIGPIPE, SIG_IGN);
	@autoreleasepool {
		const char *off = getenv("LIBEROXS_CLIPBOARD"), *name = getenv("LIBEROXS_PASTEBOARD");
		if (!program && (!off || strcmp(off, "0"))) board = name ? [NSPasteboard pasteboardWithName:@(name)] : NSPasteboard.generalPasteboard;
		seen = -1;
		NSApplication *app = [NSApplication sharedApplication];
		app.activationPolicy = hub ? NSApplicationActivationPolicyAccessory : NSApplicationActivationPolicyRegular;
		id viewer = hub ? [Hub new] : [Viewer new];
		app.delegate = viewer;
		[app run];
	}
	return 0;
}
