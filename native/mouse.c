// Thin CoreGraphics wrapper so Bun FFI only deals with scalar args.
#include <ApplicationServices/ApplicationServices.h>
#include <stdlib.h>
#include <unistd.h>

#define DOUBLE_CLICK_SECONDS 0.4
#define DOUBLE_CLICK_RADIUS 6.0

static int left_down = 0;
static int right_down = 0;
static int click_count = 0;
static int last_button = -1;
static CFAbsoluteTime last_click_time = 0;
static CGPoint last_click_point = {0, 0};

static CGPoint current_pos(void) {
  CGEventRef e = CGEventCreate(NULL);
  CGPoint p = CGEventGetLocation(e);
  CFRelease(e);
  return p;
}

static void post(CGEventType type, CGPoint p, CGMouseButton button, int clicks) {
  CGEventRef e = CGEventCreateMouseEvent(NULL, type, p, button);
  if (clicks > 0) CGEventSetIntegerValueField(e, kCGMouseEventClickState, clicks);
  CGEventPost(kCGHIDEventTap, e);
  CFRelease(e);
}

// Keep the cursor on a real display; when it leaves every screen, clamp to the one it was on.
static CGPoint clamp_to_displays(CGPoint from, CGPoint to) {
  uint32_t count = 0;
  CGDirectDisplayID id;
  if (CGGetDisplaysWithPoint(to, 1, &id, &count) == kCGErrorSuccess && count > 0) return to;
  if (CGGetDisplaysWithPoint(from, 1, &id, &count) != kCGErrorSuccess || count == 0) id = CGMainDisplayID();
  CGRect b = CGDisplayBounds(id);
  CGPoint p = to;
  if (p.x < b.origin.x) p.x = b.origin.x;
  if (p.y < b.origin.y) p.y = b.origin.y;
  if (p.x > b.origin.x + b.size.width - 1) p.x = b.origin.x + b.size.width - 1;
  if (p.y > b.origin.y + b.size.height - 1) p.y = b.origin.y + b.size.height - 1;
  return p;
}

int is_trusted(int prompt) {
  const void *keys[] = {kAXTrustedCheckOptionPrompt};
  const void *values[] = {prompt ? kCFBooleanTrue : kCFBooleanFalse};
  CFDictionaryRef opts = CFDictionaryCreate(NULL, keys, values, 1, &kCFTypeDictionaryKeyCallBacks,
                                            &kCFTypeDictionaryValueCallBacks);
  int ok = AXIsProcessTrustedWithOptions(opts);
  CFRelease(opts);
  return ok;
}

void move_by(double dx, double dy) {
  CGPoint from = current_pos();
  CGPoint to = clamp_to_displays(from, CGPointMake(from.x + dx, from.y + dy));
  if (left_down) {
    post(kCGEventLeftMouseDragged, to, kCGMouseButtonLeft, 0);
  } else if (right_down) {
    post(kCGEventRightMouseDragged, to, kCGMouseButtonRight, 0);
  } else {
    post(kCGEventMouseMoved, to, kCGMouseButtonLeft, 0);
  }
}

// button: 0 = left, 1 = right. macOS reads double clicks from the click-state field, so count them here.
void button_down(int button) {
  CGPoint p = current_pos();
  CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
  double dist = hypot(p.x - last_click_point.x, p.y - last_click_point.y);
  if (button == last_button && now - last_click_time < DOUBLE_CLICK_SECONDS && dist < DOUBLE_CLICK_RADIUS) {
    click_count++;
  } else {
    click_count = 1;
  }
  last_button = button;
  last_click_time = now;
  last_click_point = p;

  if (button == 0) {
    left_down = 1;
    post(kCGEventLeftMouseDown, p, kCGMouseButtonLeft, click_count);
  } else {
    right_down = 1;
    post(kCGEventRightMouseDown, p, kCGMouseButtonRight, click_count);
  }
}

void button_up(int button) {
  CGPoint p = current_pos();
  if (button == 0) {
    if (!left_down) return;
    left_down = 0;
    post(kCGEventLeftMouseUp, p, kCGMouseButtonLeft, click_count);
  } else {
    if (!right_down) return;
    right_down = 0;
    post(kCGEventRightMouseUp, p, kCGMouseButtonRight, click_count);
  }
}

void release_all(void) {
  button_up(0);
  button_up(1);
}

void scroll_by(double dx, double dy) {
  CGEventRef e = CGEventCreateScrollWheelEvent2(NULL, kCGScrollEventUnitPixel, 2, (int32_t)dy, (int32_t)dx, 0);
  CGEventPost(kCGHIDEventTap, e);
  CFRelease(e);
}

static void post_key(CGKeyCode code) {
  CGEventRef down = CGEventCreateKeyboardEvent(NULL, code, true);
  CGEventRef up = CGEventCreateKeyboardEvent(NULL, code, false);
  CGEventPost(kCGHIDEventTap, down);
  CGEventPost(kCGHIDEventTap, up);
  CFRelease(down);
  CFRelease(up);
}

static void post_arrow(CGKeyCode code) {
  // Real arrow keys carry the numeric-pad and fn flags; some apps ignore arrows without them.
  CGEventRef down = CGEventCreateKeyboardEvent(NULL, code, true);
  CGEventRef up = CGEventCreateKeyboardEvent(NULL, code, false);
  CGEventSetFlags(down, kCGEventFlagMaskNumericPad | kCGEventFlagMaskSecondaryFn);
  CGEventSetFlags(up, kCGEventFlagMaskNumericPad | kCGEventFlagMaskSecondaryFn);
  CGEventPost(kCGHIDEventTap, down);
  CGEventPost(kCGHIDEventTap, up);
  CFRelease(down);
  CFRelease(up);
}

// key: 0 = backspace, 1 = return, 2 = left arrow, 3 = right arrow, 4 = down arrow, 5 = up arrow.
// count is how many times to press it.
void type_key(int key, int count) {
  if (count < 1) return;
  if (count > 2000) count = 2000;
  if (key >= 2 && key <= 5) {
    static const CGKeyCode arrows[] = {123, 124, 125, 126}; // left, right, down, up
    for (int i = 0; i < count; i++) post_arrow(arrows[key - 2]);
    return;
  }
  CGKeyCode code = key == 1 ? 36 : 51;
  for (int i = 0; i < count; i++) post_key(code);
}

// Types into the focused app. Long strings are split so the event stays within the unicode limit,
// and a trailing high surrogate is not left at the end of a chunk.
void type_text(const char *utf8) {
  if (!utf8 || !utf8[0]) return;
  CFStringRef text = CFStringCreateWithCString(NULL, utf8, kCFStringEncodingUTF8);
  if (!text) return;
  CFIndex length = CFStringGetLength(text);
  if (length > 20000) length = 20000;
  UniChar *chars = malloc((size_t)length * sizeof(UniChar));
  if (!chars) {
    CFRelease(text);
    return;
  }
  CFStringGetCharacters(text, CFRangeMake(0, length), chars);
  CFRelease(text);

  const CFIndex chunk = 20;
  for (CFIndex i = 0; i < length;) {
    CFIndex n = length - i;
    if (n > chunk) n = chunk;
    if (i + n < length && chars[i + n - 1] >= 0xD800 && chars[i + n - 1] <= 0xDBFF) n--;
    if (n <= 0) break;
    CGEventRef down = CGEventCreateKeyboardEvent(NULL, 0, true);
    CGEventKeyboardSetUnicodeString(down, (UniCharCount)n, chars + i);
    CGEventPost(kCGHIDEventTap, down);
    CFRelease(down);
    CGEventRef up = CGEventCreateKeyboardEvent(NULL, 0, false);
    CGEventPost(kCGHIDEventTap, up);
    CFRelease(up);
    i += n;
    if (i < length) usleep(1000);
  }
  free(chars);
}
