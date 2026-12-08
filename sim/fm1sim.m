// SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception
// FM1 simulator for macOS: runs the firmware's own C code (screen.c, the
// synth panel, sh101.c and the SDK simulator shims in web/engine) with live
// audio, the 240x240 LCD, the buttons, encoders, keys and LEDs.
//
// Build: sim/build.sh  ->  build/sim/FM1 Synth.app
//
// Mouse: click buttons and keys; scroll (or drag up/down) over a knob.
// Keyboard: see the legend in the window.
#import <Cocoa/Cocoa.h>
#import <AudioToolbox/AudioToolbox.h>
#import <CoreMIDI/CoreMIDI.h>
#include <stdatomic.h>
#include <pthread.h>
#include <unistd.h>
#include <stdint.h>

void sim_boot(unsigned clear);
void sim_control(unsigned kind, unsigned index, int value);
const float *sim_render(void);
const uint8_t *sim_state(void);
const uint16_t *sim_pixels(void);
uint8_t *sim_flash(void);
uint32_t sim_flash_revision(void);
uint32_t sim_frame_revision(void);
unsigned fm1_flash_size(void);

enum { BLOCK = 128 };
static NSString *flashPath;

// ---- Control events: UI thread -> audio thread (lock-free ring) -----------
typedef struct { uint8_t kind, index; int16_t value; } Event;
enum { RING = 1024 };
static Event ring[RING];
static _Atomic unsigned ringWrite, ringRead;
static void post(unsigned kind, unsigned index, int value)
{
    unsigned w = atomic_load(&ringWrite), next = (w + 1) % RING;
    if (next == atomic_load(&ringRead)) return;
    ring[w] = (Event){(uint8_t)kind, (uint8_t)index, (int16_t)value};
    atomic_store(&ringWrite, next);
}
// The firmware runs only on the audio thread. The UI reads these copies,
// which the audio thread refreshes after each block when they change.
static uint16_t pixelSnap[240 * 240];
static uint8_t stateSnap[225];
static uint8_t *flashSnap;
static _Atomic int flashDirty;
static uint32_t lastFrame = ~0u, lastFlash;

// ---- MIDI in: an FM1 (or any controller) over USB plays the simulator ------
// Notes map onto the panel keys (F3..G5, folded by octaves into range), so
// they also step-write with REC; Start/Continue/Stop press PLAY. Anything
// else is shown in the window, to see what a controller sends.
static char midiLast[96] = "midi: waiting";
static _Atomic unsigned playState;   /* toggled by Start/Stop */
static void midiMessage(const uint8_t *m, unsigned n, const char *from)
{
    unsigned status = m[0] & 0xf0U;
    if ((status == 0x90 || status == 0x80) && n >= 3) {
        int note = m[1];
        while (note < 53) note += 12;
        while (note > 79) note -= 12;
        post(1, (unsigned)(note - 53), status == 0x90 && m[2] ? 1 : 0);
    } else if (m[0] == 0xfa || m[0] == 0xfb || m[0] == 0xfc) {
        unsigned want = m[0] != 0xfc;
        if (atomic_exchange(&playState, want) != want) { post(0, 12 /* PLAY */, 1); post(0, 12, 0); }
    }
    if (m[0] == 0xf8 || m[0] == 0xfe) return;   /* clock / active sensing: not shown */
    char hex[40] = "";
    for (unsigned i = 0; i < n && i < 8; ++i) snprintf(hex + strlen(hex), sizeof hex - strlen(hex), " %02x", m[i]);
    snprintf(midiLast, sizeof midiLast, "midi from %s:%s", from, hex);
}
static void midiRead(const MIDIPacketList *list, void *ref, void *src)
{
    (void)ref;
    const MIDIPacket *p = &list->packet[0];
    for (UInt32 k = 0; k < list->numPackets; ++k, p = MIDIPacketNext(p)) {
        unsigned i = 0;
        while (i < p->length) {
            uint8_t st = p->data[i];
            unsigned n = st >= 0xf0 ? 1U : ((st & 0xe0) == 0xc0 ? 2U : 3U);
            if (st < 0x80) { ++i; continue; }
            if (st == 0xf0) { while (i < p->length && p->data[i] != 0xf7) ++i; ++i; continue; }
            if (i + n > p->length) break;
            midiMessage(p->data + i, n, (const char *)src);
            i += n;
        }
    }
}
static void startMidi(void)
{
    static MIDIClientRef client;
    static MIDIPortRef port;
    MIDIClientCreate(CFSTR("FM1 Synth"), NULL, NULL, &client);
    MIDIInputPortCreate(client, CFSTR("in"), midiRead, NULL, &port);
    for (ItemCount i = 0; i < MIDIGetNumberOfSources(); ++i) {
        MIDIEndpointRef e = MIDIGetSource(i);
        CFStringRef name = NULL;
        MIDIObjectGetStringProperty(e, kMIDIPropertyDisplayName, &name);
        const char *c = name ? strdup(((__bridge NSString *)name).UTF8String) : "midi";
        MIDIPortConnectSource(port, e, (void *)c);
    }
}

// ---- Audio -------------------------------------------------------------------
// The firmware runs on its own thread, rendering about 17 ms ahead into a
// ring the audio callback only reads. Screen work (which the firmware does
// inside its control poll) can then never make the audio miss a deadline,
// whatever buffer size the audio interface uses.
enum { AUDIO_RING = 8192, AHEAD = 768 };
static float audioRing[AUDIO_RING * 2];
static _Atomic unsigned audioWrite, audioRead;
static _Atomic unsigned dropouts;
static float level = 0.8f;
static void renderBlock(void)
{
    int enc[7] = {0};
    unsigned rd = atomic_load(&ringRead);
    while (rd != atomic_load(&ringWrite)) {
        Event e = ring[rd];
        if (e.kind == 2) enc[e.index] += e.value; else sim_control(e.kind, e.index, e.value);
        rd = (rd + 1) % RING;
    }
    atomic_store(&ringRead, rd);
    for (unsigned k = 0; k < 7; ++k)
        if (enc[k]) sim_control(2, k, enc[k] > 127 ? 127 : enc[k] < -127 ? -127 : enc[k]);
    const float *pcm = sim_render();
    unsigned w = atomic_load(&audioWrite);
    for (unsigned k = 0; k < BLOCK; ++k) {
        audioRing[((w + k) % AUDIO_RING) * 2] = pcm[2 * k];
        audioRing[((w + k) % AUDIO_RING) * 2 + 1] = pcm[2 * k + 1];
    }
    atomic_store(&audioWrite, (w + BLOCK) % AUDIO_RING);
    if (sim_frame_revision() != lastFrame) {
        lastFrame = sim_frame_revision();
        memcpy(pixelSnap, sim_pixels(), sizeof pixelSnap);
    }
    memcpy(stateSnap, sim_state(), sizeof stateSnap);
    if (sim_flash_revision() != lastFlash) {
        lastFlash = sim_flash_revision();
        memcpy(flashSnap, sim_flash(), fm1_flash_size());
        atomic_store(&flashDirty, 1);
    }
}
static unsigned queued(void) { return (atomic_load(&audioWrite) - atomic_load(&audioRead) + AUDIO_RING) % AUDIO_RING; }
static void *firmwareThread(void *arg)
{
    (void)arg;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    for (;;) {
        while (queued() < AHEAD) renderBlock();
        usleep(1000);
    }
    return NULL;
}
static OSStatus render(void *ref, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *ts,
                       UInt32 bus, UInt32 frames, AudioBufferList *io)
{
    (void)ref; (void)flags; (void)ts; (void)bus;
    float *l = io->mBuffers[0].mData, *r = io->mNumberBuffers > 1 ? io->mBuffers[1].mData : NULL;
    unsigned rd = atomic_load(&audioRead), have = queued();
    if (have < frames) atomic_fetch_add(&dropouts, 1);
    for (UInt32 i = 0; i < frames; ++i) {
        float a = 0, b = 0;
        if (i < have) { a = audioRing[rd * 2]; b = audioRing[rd * 2 + 1]; rd = (rd + 1) % AUDIO_RING; }
        l[i] = a * level;
        if (r) r[i] = b * level;
    }
    atomic_store(&audioRead, rd);
    return noErr;
}
static AudioUnit startAudio(void)
{
    AudioComponentDescription d = {kAudioUnitType_Output, kAudioUnitSubType_DefaultOutput, kAudioUnitManufacturer_Apple, 0, 0};
    AudioComponent c = AudioComponentFindNext(NULL, &d);
    AudioUnit unit;
    AudioComponentInstanceNew(c, &unit);
    AudioStreamBasicDescription f = {0};
    f.mSampleRate = 44100; f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsNonInterleaved | kAudioFormatFlagIsPacked;
    f.mChannelsPerFrame = 2; f.mBitsPerChannel = 32; f.mFramesPerPacket = 1; f.mBytesPerFrame = 4; f.mBytesPerPacket = 4;
    AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &f, sizeof f);
    AURenderCallbackStruct cb = {render, NULL};
    AudioUnitSetProperty(unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cb, sizeof cb);
    AudioUnitInitialize(unit);
    AudioOutputUnitStart(unit);
    return unit;
}

// ---- Panel geometry ------------------------------------------------------------
enum { OCT_DOWN, OCT_UP, FX, SCL, ENV, LFO, EDIT, GLO, HOME, SAVE, ARP, SEQ, PLAY, REC };
static NSString *const buttonNames[14] = {@"OCT-", @"OCT+", @"FX", @"SCL", @"ENV", @"LFO", @"EDIT", @"GLO",
                                          @"HOME", @"SAVE", @"ARP", @"SEQ", @"PLAY", @"REC"};
static NSString *const buttonHelp[14] = {@"octave", @"octave", @"fx/delay", @"filter", @"envelope", @"lfo",
                                         @"osc/mixer", @"main", @"clear step", @"save/load", @"dice", @"sequence",
                                         @"play", @"step write"};
static NSString *const encoderNames[7] = {@"SELECT", @"ALGO", @"K1", @"K2", @"K3", @"K4", @"PRESETS"};
static NSString *const encoderHelp[7] = {@"cursor", @"length", @"", @"", @"", @"", @"5th"};

@interface Panel : NSView
@end
@implementation Panel {
    NSTimer *timer;
    int pressedButton, pressedKey, dragEncoder;
    CGFloat dragY;
    NSMutableSet *heldKeys;
    float knob;
}
- (instancetype)initWithFrame:(NSRect)r
{
    if ((self = [super initWithFrame:r])) {
        pressedButton = pressedKey = dragEncoder = -1;
        heldKeys = [NSMutableSet set];
        knob = 1.0f;
        timer = [NSTimer scheduledTimerWithTimeInterval:1.0 / 60 repeats:YES block:^(NSTimer *t) {
            (void)t; [self setNeedsDisplay:YES];
            if (atomic_exchange(&flashDirty, 0)) [self saveFlash];
        }];
    }
    return self;
}
- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
// Layout (points, flipped).
static NSRect lcdRect(void) { return NSMakeRect(40, 40, 480, 480); }
static NSPoint encoderCenter(int i)
{
    if (i == 0) return NSMakePoint(600, 90);       // SELECT
    if (i == 1) return NSMakePoint(700, 90);       // ALGO
    if (i == 6) return NSMakePoint(800, 90);       // PRESETS
    return NSMakePoint(100 + (i - 2) * 120, 570);  // K1..K4 under the screen
}
static NSRect buttonRect(int b)
{
    static const int order[14] = {LFO, EDIT, SCL, ENV, GLO, FX, SEQ, ARP, HOME, SAVE, OCT_DOWN, OCT_UP, REC, PLAY};
    int at = 0;
    for (int k = 0; k < 14; ++k) if (order[k] == b) at = k;
    int col = at % 4, row = at / 4;
    return NSMakeRect(565 + col * 75, 170 + row * 70, 64, 40);
}
static const int whiteOf[27] = {0, -1, 1, -1, 2, -1, 3, 4, -1, 5, -1, 6, 7, -1, 8, -1, 9, 10, -1, 11, -1, 12, 13, -1, 14, -1, 15};
static NSRect keyRect(int k)
{
    if (whiteOf[k] >= 0) return NSMakeRect(40 + whiteOf[k] * 52, 640, 50, 150);
    int left = whiteOf[k - 1];
    return NSMakeRect(40 + left * 52 + 34, 640, 34, 92);
}
static NSRect masterRect(void) { return NSMakeRect(565, 470, 290, 24); }

- (void)drawText:(NSString *)s at:(NSPoint)p size:(CGFloat)size color:(NSColor *)c center:(BOOL)center
{
    NSDictionary *a = @{NSFontAttributeName: [NSFont monospacedSystemFontOfSize:size weight:NSFontWeightMedium],
                        NSForegroundColorAttributeName: c};
    NSSize sz = [s sizeWithAttributes:a];
    [s drawAtPoint:center ? NSMakePoint(p.x - sz.width / 2, p.y) : p withAttributes:a];
}
- (void)drawRect:(NSRect)dirty
{
    (void)dirty;
    [[NSColor colorWithWhite:0.11 alpha:1] setFill];
    NSRectFill(self.bounds);
    const uint8_t *state = stateSnap;
    // LCD
    const uint16_t *px = pixelSnap;
    static uint8_t rgb[240 * 240 * 4];
    for (int i = 0; i < 240 * 240; ++i) {
        uint16_t p = px[i];
        rgb[i * 4] = (uint8_t)(((p >> 11) & 31) * 255 / 31);
        rgb[i * 4 + 1] = (uint8_t)(((p >> 5) & 63) * 255 / 63);
        rgb[i * 4 + 2] = (uint8_t)((p & 31) * 255 / 31);
        rgb[i * 4 + 3] = 255;
    }
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef bm = CGBitmapContextCreate(rgb, 240, 240, 8, 240 * 4, cs, (CGBitmapInfo)kCGImageAlphaNoneSkipLast);
    CGImageRef img = CGBitmapContextCreateImage(bm);
    CGContextRef ctx = NSGraphicsContext.currentContext.CGContext;
    CGContextSaveGState(ctx);
    CGContextSetInterpolationQuality(ctx, kCGInterpolationNone);
    NSRect lr = lcdRect();
    CGContextTranslateCTM(ctx, lr.origin.x, lr.origin.y + lr.size.height);
    CGContextScaleCTM(ctx, 1, -1);
    CGContextDrawImage(ctx, CGRectMake(0, 0, lr.size.width, lr.size.height), img);
    CGContextRestoreGState(ctx);
    CGImageRelease(img); CGContextRelease(bm); CGColorSpaceRelease(cs);
    [[NSColor colorWithWhite:0.3 alpha:1] setStroke];
    [NSBezierPath strokeRect:NSInsetRect(lr, -2, -2)];

    NSColor *label = [NSColor colorWithWhite:0.85 alpha:1], *dim = [NSColor colorWithWhite:0.5 alpha:1];
    NSColor *orange = [NSColor colorWithRed:0.9 green:0.41 blue:0.09 alpha:1];
    // Encoders
    for (int i = 0; i < 7; ++i) {
        NSPoint c = encoderCenter(i);
        [[NSColor colorWithWhite:0.22 alpha:1] setFill];
        [[NSBezierPath bezierPathWithOvalInRect:NSMakeRect(c.x - 26, c.y - 26, 52, 52)] fill];
        [[NSColor colorWithWhite:dragEncoder == i ? 0.6 : 0.4 alpha:1] setStroke];
        NSBezierPath *ring = [NSBezierPath bezierPathWithOvalInRect:NSMakeRect(c.x - 26, c.y - 26, 52, 52)];
        ring.lineWidth = 2; [ring stroke];
        [self drawText:encoderNames[i] at:NSMakePoint(c.x, c.y + 30) size:11 color:label center:YES];
        if (encoderHelp[i].length) [self drawText:encoderHelp[i] at:NSMakePoint(c.x, c.y - 8) size:10 color:dim center:YES];
    }
    // Buttons with LEDs
    for (int b = 0; b < 14; ++b) {
        NSRect r = buttonRect(b);
        unsigned lit = state[168 + b];
        [(pressedButton == b ? [NSColor colorWithWhite:0.45 alpha:1] : [NSColor colorWithWhite:0.25 alpha:1]) setFill];
        [[NSBezierPath bezierPathWithRoundedRect:r xRadius:6 yRadius:6] fill];
        [(lit ? orange : [NSColor colorWithWhite:0.15 alpha:1]) setFill];
        [[NSBezierPath bezierPathWithOvalInRect:NSMakeRect(NSMaxX(r) - 12, r.origin.y + 4, 8, 8)] fill];
        [self drawText:buttonNames[b] at:NSMakePoint(NSMidX(r), r.origin.y + 6) size:12 color:label center:YES];
        [self drawText:buttonHelp[b] at:NSMakePoint(NSMidX(r), r.origin.y + 23) size:9 color:dim center:YES];
    }
    // MASTER
    NSRect m = masterRect();
    [[NSColor colorWithWhite:0.22 alpha:1] setFill];
    NSRectFill(m);
    [orange setFill];
    NSRectFill(NSMakeRect(m.origin.x, m.origin.y, m.size.width * knob, m.size.height));
    [self drawText:@"MASTER" at:NSMakePoint(m.origin.x, m.origin.y - 18) size:11 color:label center:NO];
    // Keys: whites first, then blacks on top
    for (int pass = 0; pass < 2; ++pass)
        for (int k = 0; k < 27; ++k) {
            if ((whiteOf[k] >= 0) != (pass == 0)) continue;
            NSRect r = keyRect(k);
            unsigned lit = state[168 + 14 + k];
            NSColor *fill = pass == 0 ? (lit ? [NSColor colorWithRed:1 green:0.82 blue:0.65 alpha:1] : [NSColor colorWithWhite:0.92 alpha:1])
                                      : (lit ? orange : [NSColor colorWithWhite:0.12 alpha:1]);
            [fill setFill];
            [[NSBezierPath bezierPathWithRoundedRect:r xRadius:3 yRadius:3] fill];
        }
    // Legend
    [self drawText:@"keys: a s d f g h j k l ; ' (white)  w e r y u o p [ (black)    arrows: SELECT / ALGO    "
                    "1-7: LFO EDIT SCL ENV GLO FX SEQ    space PLAY  return REC  delete HOME  tab ARP  0 SAVE  -/= OCT"
                    at:NSMakePoint(40, 805) size:10 color:dim center:NO];
    [self drawText:@(midiLast) at:NSMakePoint(565, 520) size:11 color:orange center:NO];
    [self drawText:[NSString stringWithFormat:@"audio dropouts: %u", atomic_load(&dropouts)]
                at:NSMakePoint(565, 538) size:11 color:(atomic_load(&dropouts) ? orange : dim) center:NO];
    [self drawText:@"scroll or drag over a knob to turn it    keyboard knobs (down/up):  K1 z/x  K2 c/v  K3 b/n  K4 m/,  PRESETS ./"
                    at:NSMakePoint(40, 822) size:10 color:dim center:NO];
}
- (int)encoderAt:(NSPoint)p
{
    for (int i = 0; i < 7; ++i) {
        NSPoint c = encoderCenter(i);
        if ((p.x - c.x) * (p.x - c.x) + (p.y - c.y) * (p.y - c.y) < 30 * 30) return i;
    }
    return -1;
}
- (int)keyAt:(NSPoint)p
{
    for (int k = 0; k < 27; ++k) if (whiteOf[k] < 0 && NSPointInRect(p, keyRect(k))) return k;
    for (int k = 0; k < 27; ++k) if (whiteOf[k] >= 0 && NSPointInRect(p, keyRect(k))) return k;
    return -1;
}
- (void)mouseDown:(NSEvent *)e
{
    NSPoint p = [self convertPoint:e.locationInWindow fromView:nil];
    for (int b = 0; b < 14; ++b)
        if (NSPointInRect(p, buttonRect(b))) { pressedButton = b; post(0, b, 1); return; }
    int k = [self keyAt:p];
    if (k >= 0) { pressedKey = k; post(1, k, 1); return; }
    int enc = [self encoderAt:p];
    if (enc >= 0) { dragEncoder = enc; dragY = p.y; return; }
    if (NSPointInRect(p, NSInsetRect(masterRect(), 0, -6))) [self setMaster:p];
}
- (void)setMaster:(NSPoint)p
{
    NSRect m = masterRect();
    knob = (float)fmin(1, fmax(0, (p.x - m.origin.x) / m.size.width));
    post(3, 0, (int)(knob * 1023));
}
- (void)mouseDragged:(NSEvent *)e
{
    NSPoint p = [self convertPoint:e.locationInWindow fromView:nil];
    if (dragEncoder >= 0) {
        int steps = (int)((dragY - p.y) / 8);
        if (steps) { post(2, dragEncoder, steps); dragY -= steps * 8; }
        return;
    }
    if (NSPointInRect(p, NSInsetRect(masterRect(), -20, -20))) [self setMaster:p];
}
- (void)mouseUp:(NSEvent *)e
{
    (void)e;
    if (pressedButton >= 0) post(0, pressedButton, 0);
    if (pressedKey >= 0) post(1, pressedKey, 0);
    pressedButton = pressedKey = dragEncoder = -1;
}
- (void)scrollWheel:(NSEvent *)e
{
    static CGFloat accum[7];
    NSPoint p = [self convertPoint:e.locationInWindow fromView:nil];
    int enc = [self encoderAt:p];
    if (enc < 0) return;
    accum[enc] += e.hasPreciseScrollingDeltas ? e.scrollingDeltaY / 12 : e.scrollingDeltaY;
    int steps = (int)accum[enc];
    if (steps) { post(2, enc, steps); accum[enc] -= steps; }
}
// Keyboard: white keys on the home row, black keys above (F3 = 'a').
static int noteKey(NSString *c)
{
    static NSString *const map[27] = {@"a", @"w", @"s", @"e", @"d", @"r", @"f", @"g", @"y", @"h", @"u", @"j", @"k",
                                      @"o", @"l", @"p", @";", @"[", @"'", @"", @"", @"", @"", @"", @"", @"", @""};
    for (int i = 0; i < 19; ++i) if ([c isEqualToString:map[i]]) return i;
    return -1;
}
static int buttonKey(NSEvent *e)
{
    switch (e.keyCode) {
    case 49: return PLAY;      // space
    case 36: return REC;       // return
    case 51: return HOME;      // delete
    case 48: return ARP;       // tab
    }
    NSString *c = e.charactersIgnoringModifiers;
    static NSString *const digits[8] = {@"1", @"2", @"3", @"4", @"5", @"6", @"7", @"0"};
    static const int pages[8] = {LFO, EDIT, SCL, ENV, GLO, FX, SEQ, SAVE};
    for (int i = 0; i < 8; ++i) if ([c isEqualToString:digits[i]]) return pages[i];
    if ([c isEqualToString:@"-"]) return OCT_DOWN;
    if ([c isEqualToString:@"="]) return OCT_UP;
    return -1;
}
- (void)keyDown:(NSEvent *)e
{
    if (e.isARepeat) return;
    switch (e.keyCode) {
    case 123: post(2, 0, -1); return;  // left: SELECT
    case 124: post(2, 0, 1); return;   // right
    case 126: post(2, 1, 1); return;   // up: ALGO
    case 125: post(2, 1, -1); return;  // down
    }
    // K1..K4, PRESETS: z/x, c/v, b/n, m/,  and  ./ (down/up)
    static NSString *const encKeys[10] = {@"z", @"x", @"c", @"v", @"b", @"n", @"m", @",", @".", @"/"};
    for (int i = 0; i < 10; ++i)
        if ([e.charactersIgnoringModifiers isEqualToString:encKeys[i]]) { post(2, 2 + i / 2, i % 2 ? 1 : -1); return; }
    int b = buttonKey(e);
    if (b >= 0) { post(0, b, 1); return; }
    int k = noteKey(e.charactersIgnoringModifiers);
    if (k >= 0 && ![heldKeys containsObject:@(k)]) { [heldKeys addObject:@(k)]; post(1, k, 1); }
}
- (void)keyUp:(NSEvent *)e
{
    int b = buttonKey(e);
    if (b >= 0) { post(0, b, 0); return; }
    int k = noteKey(e.charactersIgnoringModifiers);
    if (k >= 0) { [heldKeys removeObject:@(k)]; post(1, k, 0); }
}
- (void)saveFlash
{
    NSData *d = [NSData dataWithBytes:flashSnap length:fm1_flash_size()];
    [d writeToFile:flashPath atomically:YES];
}
@end

// The simulator's Flash persists between runs (build/sim/flash.bin), so
// saved slots survive a restart like on the device.
@interface AppDelegate : NSObject <NSApplicationDelegate>
@end
@implementation AppDelegate { NSWindow *window; AudioUnit audio; Panel *panel; uint32_t lastFlash; }
- (void)applicationDidFinishLaunching:(NSNotification *)n
{
    (void)n;
    NSData *saved = [NSData dataWithContentsOfFile:flashPath];
    flashSnap = malloc(fm1_flash_size());
    if (saved.length == fm1_flash_size()) {
        memcpy(sim_flash(), saved.bytes, saved.length);
        sim_boot(2);
    } else sim_boot(3);
    memcpy(flashSnap, sim_flash(), fm1_flash_size());
    lastFlash = sim_flash_revision();
    memcpy(pixelSnap, sim_pixels(), sizeof pixelSnap);
    memcpy(stateSnap, sim_state(), sizeof stateSnap);
    window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 900, 845)
                                         styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable
                                           backing:NSBackingStoreBuffered defer:NO];
    window.title = @"normalbyproxy synth - FM1 simulator";
    panel = [[Panel alloc] initWithFrame:NSMakeRect(0, 0, 900, 845)];
    window.contentView = panel;
    [window center];
    [window makeKeyAndOrderFront:nil];
    [window makeFirstResponder:panel];
    for (unsigned k = 0; k < AHEAD / BLOCK; ++k) renderBlock();   /* prime the ring */
    pthread_t t;
    pthread_create(&t, NULL, firmwareThread, NULL);
    audio = startAudio();
    startMidi();
    [NSApp activateIgnoringOtherApps:YES];
}
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)a { (void)a; return YES; }
- (void)applicationWillTerminate:(NSNotification *)n
{
    (void)n;
    AudioOutputUnitStop(audio);
    [panel saveFlash];
}
@end

int main(int argc, const char **argv)
{
    (void)argc;
    NSString *exe = [NSString stringWithUTF8String:argv[0]];
    // .app/Contents/MacOS/exe -> keep flash.bin next to the .app
    NSString *dir = [[[[exe stringByDeletingLastPathComponent] stringByDeletingLastPathComponent]
                      stringByDeletingLastPathComponent] stringByDeletingLastPathComponent];
    flashPath = [dir stringByAppendingPathComponent:@"flash.bin"];
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        app.activationPolicy = NSApplicationActivationPolicyRegular;
        AppDelegate *d = [AppDelegate new];
        app.delegate = d;
        [app run];
    }
    return 0;
}
