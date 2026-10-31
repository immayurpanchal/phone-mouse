// Thin CoreGraphics wrapper so Bun FFI only deals with scalar args.
#include <ApplicationServices/ApplicationServices.h>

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
