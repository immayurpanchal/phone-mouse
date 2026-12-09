// Brightness for the display under the cursor, and system output volume.
// Built-in panels use the backlight. HDMI / DisplayPort monitors use DDC/CI.
// IOAVService is private: resolved at runtime so Intel builds still link.
#include <ApplicationServices/ApplicationServices.h>
#include <CoreAudio/CoreAudio.h>
#include <IOKit/graphics/IOGraphicsLib.h>
#include <IOKit/i2c/IOI2CInterface.h>
#include <dlfcn.h>
#include <math.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>

typedef CFTypeRef IOAVServiceRef;
typedef IOAVServiceRef (*av_create_fn)(CFAllocatorRef allocator, io_service_t service);
typedef IOReturn (*av_read_fn)(IOAVServiceRef service, uint32_t chip, uint32_t offset, void *buffer, uint32_t length);
typedef IOReturn (*av_write_fn)(IOAVServiceRef service, uint32_t chip, uint32_t address, void *buffer, uint32_t length);

static av_create_fn av_create = NULL;
static av_read_fn av_read = NULL;
static av_write_fn av_write = NULL;

static int (*ds_can)(CGDirectDisplayID) = NULL;
static int (*ds_get)(CGDirectDisplayID, float *) = NULL;
static int (*ds_set)(CGDirectDisplayID, float) = NULL;

static struct {
  CGDirectDisplayID id;
  int ready;
  int builtin;
  int supported;
  int failures;
  double level;
  int max_value;
  IOAVServiceRef av;
  uint32_t chip;
  IOI2CConnectRef i2c;
  CFAbsoluteTime next_probe;
} cache;

static atomic_int displays_changed = 0;

static void on_display_change(CGDirectDisplayID display, CGDisplayChangeSummaryFlags flags, void *user) {
  (void)display;
  (void)flags;
  (void)user;
  atomic_store(&displays_changed, 1);
}

static void watch_displays(void) {
  static int armed = 0;
  if (armed) return;
  armed = 1;
  CGDisplayRegisterReconfigurationCallback(on_display_change, NULL);
}

static void load_ds(void) {
  static int loaded = 0;
  if (loaded) return;
  loaded = 1;
  void *lib = dlopen("/System/Library/PrivateFrameworks/DisplayServices.framework/DisplayServices", RTLD_LAZY);
  if (!lib) return;
  ds_can = dlsym(lib, "DisplayServicesCanChangeBrightness");
  ds_get = dlsym(lib, "DisplayServicesGetBrightness");
  ds_set = dlsym(lib, "DisplayServicesSetBrightness");
}

static void load_av(void) {
  static int loaded = 0;
  if (loaded) return;
  loaded = 1;
  void *lib = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
  if (!lib) return;
  av_create = dlsym(lib, "IOAVServiceCreateWithService");
  av_read = dlsym(lib, "IOAVServiceReadI2C");
  av_write = dlsym(lib, "IOAVServiceWriteI2C");
}

static CGDirectDisplayID cursor_display(void) {
  CGEventRef event = CGEventCreate(NULL);
  CGPoint point = CGEventGetLocation(event);
  CFRelease(event);
  CGDirectDisplayID id = 0;
  uint32_t count = 0;
  if (CGGetDisplaysWithPoint(point, 1, &id, &count) != kCGErrorSuccess || count == 0) id = CGMainDisplayID();
  return id;
}

static int edid_ok(const uint8_t *edid) {
  if (edid[0] != 0x00 || edid[1] != 0xff || edid[7] != 0x00) return 0;
  unsigned sum = 0;
  for (int i = 0; i < 128; i++) sum += edid[i];
  return (sum & 0xff) == 0;
}

static void edid_ids(const uint8_t *edid, uint32_t *vendor, uint32_t *model, uint32_t *serial) {
  *vendor = ((uint32_t)edid[8] << 8) | edid[9];
  *model = edid[10] | ((uint32_t)edid[11] << 8);
  *serial = edid[12] | ((uint32_t)edid[13] << 8) | ((uint32_t)edid[14] << 16) | ((uint32_t)edid[15] << 24);
}

// Get VCP reply: 0x02, result, VCP code, type, max, current. Brightness code is 0x10.
static int parse_brightness(const uint8_t *buf, int length, double *level, int *max_value) {
  for (int i = 0; i + 7 < length; i++) {
    if (buf[i] != 0x02 || buf[i + 1] != 0x00 || buf[i + 2] != 0x10) continue;
    int max = (buf[i + 4] << 8) | buf[i + 5];
    int current = (buf[i + 6] << 8) | buf[i + 7];
    if (max <= 0) return 0;
    if (current < 0) current = 0;
    if (current > max) current = max;
    *level = (double)current / (double)max;
    *max_value = max;
    return 1;
  }
  return 0;
}

static int proxy_is_external(io_service_t proxy) {
  CFTypeRef location = IORegistryEntryCreateCFProperty(proxy, CFSTR("Location"), kCFAllocatorDefault, 0);
  int external = location && CFGetTypeID(location) == CFStringGetTypeID() &&
                 CFStringCompare(location, CFSTR("External"), 0) == kCFCompareEqualTo;
  if (location) CFRelease(location);
  return external;
}

// Some USB-C docks speak DDC at 0xB7 instead of 0x37.
static int proxy_is_mcdp(io_service_t proxy) {
  io_registry_entry_t parent = 0;
  if (IORegistryEntryGetParentEntry(proxy, kIOServicePlane, &parent) != KERN_SUCCESS) return 0;
  CFTypeRef kind = IORegistryEntryCreateCFProperty(parent, CFSTR("EPICProviderClass"), kCFAllocatorDefault, 0);
  int mcdp = kind && CFGetTypeID(kind) == CFStringGetTypeID() &&
             CFStringCompare(kind, CFSTR("AppleDCPMCDP29XX"), 0) == kCFCompareEqualTo;
  if (kind) CFRelease(kind);
  IOObjectRelease(parent);
  return mcdp;
}

static void release_transport(void) {
  if (cache.av) CFRelease(cache.av);
  cache.av = NULL;
  if (cache.i2c) IOI2CInterfaceClose(cache.i2c, kNilOptions);
  cache.i2c = NULL;
}

static int backlight_visit(int (*use)(io_service_t service, float current, void *ctx), void *ctx) {
  io_iterator_t iter;
  if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IODisplayConnect"), &iter) != KERN_SUCCESS)
    return 0;
  int matched = 0;
  io_service_t service;
  while ((service = IOIteratorNext(iter))) {
    float current = 0;
    if (IODisplayGetFloatParameter(service, kNilOptions, CFSTR(kIODisplayBrightnessKey), &current) == kIOReturnSuccess) {
      if (use(service, current, ctx)) matched = 1;
    }
    IOObjectRelease(service);
  }
  IOObjectRelease(iter);
  return matched;
}

static int remember_level(io_service_t service, float current, void *ctx) {
  (void)service;
  double *slot = ctx;
  if (*slot < 0) *slot = current;
  return 1;
}

static int write_level(io_service_t service, float current, void *ctx) {
  (void)current;
  return IODisplaySetFloatParameter(service, kNilOptions, CFSTR(kIODisplayBrightnessKey), *(float *)ctx) == kIOReturnSuccess;
}

static int builtin_get(CGDirectDisplayID id, double *level) {
  load_ds();
  if (ds_can && ds_get && ds_can(id)) {
    float value = 0;
    if (ds_get(id, &value) == 0 && value >= 0 && value <= 1) {
      *level = value;
      return 1;
    }
  }
  double found = -1;
  if (!backlight_visit(remember_level, &found)) return 0;
  *level = found;
  return 1;
}

static int builtin_set(CGDirectDisplayID id, double level) {
  load_ds();
  if (ds_can && ds_set && ds_can(id)) return ds_set(id, (float)level) == 0;
  float value = (float)level;
  return backlight_visit(write_level, &value);
}

static int av_read_brightness(double *level, int *max_value) {
  uint8_t request[4] = {0x82, 0x01, 0x10, 0};
  request[3] = 0x6E ^ 0x51 ^ request[0] ^ request[1] ^ request[2];
  usleep(cache.chip == 0xB7 ? 50000 : 10000);
  if (av_write(cache.av, cache.chip, 0x51, request, 4) != 0) return 0;
  uint8_t reply[12];
  memset(reply, 0, sizeof reply);
  usleep(cache.chip == 0xB7 ? 50000 : 10000);
  if (av_read(cache.av, cache.chip, 0x51, reply, sizeof reply) != 0) return 0;
  return parse_brightness(reply, (int)sizeof reply, level, max_value);
}

static int av_write_brightness(double level) {
  int max = cache.max_value > 0 ? cache.max_value : 100;
  int value = (int)llround(level * max);
  if (value < 0) value = 0;
  if (value > max) value = max;
  uint8_t packet[6];
  packet[0] = 0x84;
  packet[1] = 0x03;
  packet[2] = 0x10;
  packet[3] = (value >> 8) & 0xff;
  packet[4] = value & 0xff;
  packet[5] = 0x6E ^ 0x51 ^ packet[0] ^ packet[1] ^ packet[2] ^ packet[3] ^ packet[4];
  for (int attempt = 0; attempt < 2; attempt++) {
    usleep(cache.chip == 0xB7 ? 50000 : 10000);
    if (av_write(cache.av, cache.chip, 0x51, packet, sizeof packet) != 0) return 0;
  }
  return 1;
}

// Match the cursor's display to an external DDC service by EDID vendor, product, and serial.
static int av_attach(CGDirectDisplayID display) {
  load_av();
  if (!av_create || !av_read || !av_write) return 0;

  uint32_t vendor = CGDisplayVendorNumber(display);
  uint32_t model = CGDisplayModelNumber(display);
  uint32_t serial = CGDisplaySerialNumber(display);

  io_iterator_t iter;
  if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("DCPAVServiceProxy"), &iter) != KERN_SUCCESS)
    return 0;

  typedef struct {
    IOAVServiceRef av;
    uint32_t chip;
    int identified;
    uint32_t vendor, model, serial;
  } Sink;
  Sink sinks[8];
  int count = 0;
  io_service_t proxy;
  while ((proxy = IOIteratorNext(iter))) {
    if (!proxy_is_external(proxy)) {
      IOObjectRelease(proxy);
      continue;
    }
    IOAVServiceRef service = av_create(kCFAllocatorDefault, proxy);
    uint32_t chip = proxy_is_mcdp(proxy) ? 0xB7 : 0x37;
    IOObjectRelease(proxy);
    if (!service) continue;
    if (count >= 8) {
      CFRelease(service);
      continue;
    }
    Sink *sink = &sinks[count++];
    memset(sink, 0, sizeof *sink);
    sink->av = service;
    sink->chip = chip;
    uint8_t edid[128];
    memset(edid, 0, sizeof edid);
    if (av_read(service, 0x50, 0, edid, sizeof edid) == 0 && edid_ok(edid)) {
      sink->identified = 1;
      edid_ids(edid, &sink->vendor, &sink->model, &sink->serial);
    }
  }
  IOObjectRelease(iter);

  int chosen = -1;
  int identified = 0;
  for (int i = 0; i < count; i++) {
    if (!sinks[i].identified) continue;
    identified++;
    int serial_ok = serial == 0 || sinks[i].serial == 0 || sinks[i].serial == serial;
    if (sinks[i].vendor == vendor && sinks[i].model == model && serial_ok) {
      chosen = i;
      break;
    }
  }
  if (chosen < 0 && count == 1) chosen = 0;
  if (chosen < 0 && identified == 1) {
    for (int i = 0; i < count; i++) {
      if (sinks[i].identified) chosen = i;
    }
  }

  int attached = 0;
  for (int i = 0; i < count; i++) {
    if (i == chosen) {
      cache.av = sinks[i].av;
      cache.chip = sinks[i].chip;
      attached = 1;
    } else {
      CFRelease(sinks[i].av);
    }
  }
  return attached;
}

static int i2c_read_brightness(IOI2CConnectRef connect, double *level, int *max_value) {
  uint8_t send[5];
  send[0] = 0x51;
  send[1] = 0x82;
  send[2] = 0x01;
  send[3] = 0x10;
  send[4] = 0x6E ^ send[0] ^ send[1] ^ send[2] ^ send[3];
  uint8_t reply[16];
  memset(reply, 0, sizeof reply);

  IOI2CRequest request;
  memset(&request, 0, sizeof request);
  request.sendAddress = 0x6E;
  request.sendTransactionType = kIOI2CSimpleTransactionType;
  request.sendBuffer = (vm_address_t)send;
  request.sendBytes = sizeof send;
  request.replyAddress = 0x6F;
  request.replyTransactionType = kIOI2CDDCciReplyTransactionType;
  request.replyBuffer = (vm_address_t)reply;
  request.replyBytes = sizeof reply;
  request.minReplyDelay = 40000000ULL;
  if (IOI2CSendRequest(connect, kNilOptions, &request) != KERN_SUCCESS || request.result != KERN_SUCCESS) return 0;
  int length = request.replyBytes > 0 && request.replyBytes <= sizeof reply ? (int)request.replyBytes : (int)sizeof reply;
  return parse_brightness(reply, length, level, max_value);
}

static int i2c_write_brightness(IOI2CConnectRef connect, double level) {
  int max = cache.max_value > 0 ? cache.max_value : 100;
  int value = (int)llround(level * max);
  if (value < 0) value = 0;
  if (value > max) value = max;
  uint8_t send[7];
  send[0] = 0x51;
  send[1] = 0x84;
  send[2] = 0x03;
  send[3] = 0x10;
  send[4] = (value >> 8) & 0xff;
  send[5] = value & 0xff;
  send[6] = 0x6E ^ send[0] ^ send[1] ^ send[2] ^ send[3] ^ send[4] ^ send[5];

  IOI2CRequest request;
  memset(&request, 0, sizeof request);
  request.sendAddress = 0x6E;
  request.sendTransactionType = kIOI2CSimpleTransactionType;
  request.sendBuffer = (vm_address_t)send;
  request.sendBytes = sizeof send;
  request.replyTransactionType = kIOI2CNoTransactionType;
  if (IOI2CSendRequest(connect, kNilOptions, &request) != KERN_SUCCESS) return 0;
  return request.result == KERN_SUCCESS;
}

static int number_from(CFDictionaryRef info, CFStringRef key, uint32_t *out) {
  CFTypeRef value = CFDictionaryGetValue(info, key);
  if (!value || CFGetTypeID(value) != CFNumberGetTypeID()) return 0;
  return CFNumberGetValue(value, kCFNumberSInt32Type, out);
}

static io_service_t framebuffer_for(CGDirectDisplayID display) {
  uint32_t vendor = CGDisplayVendorNumber(display);
  uint32_t model = CGDisplayModelNumber(display);
  uint32_t serial = CGDisplaySerialNumber(display);
  io_iterator_t iter;
  if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOFramebuffer"), &iter) != KERN_SUCCESS) return 0;

  io_service_t service, found = 0;
  while ((service = IOIteratorNext(iter))) {
    io_service_t panel = IODisplayForFramebuffer(service, kNilOptions);
    if (!panel) {
      IOObjectRelease(service);
      continue;
    }
    CFDictionaryRef info = IODisplayCreateInfoDictionary(panel, kIODisplayOnlyPreferredName);
    IOObjectRelease(panel);
    uint32_t v = 0, m = 0, s = 0;
    int matched = info && number_from(info, CFSTR(kDisplayVendorID), &v) && number_from(info, CFSTR(kDisplayProductID), &m);
    if (info) number_from(info, CFSTR(kDisplaySerialNumber), &s);
    if (info) CFRelease(info);
    int serial_ok = serial == 0 || s == 0 || s == serial;
    if (matched && v == vendor && m == model && serial_ok) {
      found = service;
      break;
    }
    IOObjectRelease(service);
  }
  io_service_t extra;
  while ((extra = IOIteratorNext(iter))) IOObjectRelease(extra);
  IOObjectRelease(iter);
  return found;
}

static int i2c_attach(CGDirectDisplayID display) {
  io_service_t framebuffer = framebuffer_for(display);
  if (!framebuffer) return 0;
  IOItemCount buses = 0;
  if (IOFBGetI2CInterfaceCount(framebuffer, &buses) != KERN_SUCCESS || buses == 0) {
    IOObjectRelease(framebuffer);
    return 0;
  }
  int attached = 0;
  for (IOItemCount bus = 0; bus < buses && !attached; bus++) {
    io_service_t interface = 0;
    if (IOFBCopyI2CInterfaceForBus(framebuffer, bus, &interface) != KERN_SUCCESS) continue;
    IOI2CConnectRef connect = NULL;
    if (IOI2CInterfaceOpen(interface, kNilOptions, &connect) != KERN_SUCCESS) {
      IOObjectRelease(interface);
      continue;
    }
    IOObjectRelease(interface);
    double level = 0;
    int max = 0;
    if (i2c_read_brightness(connect, &level, &max)) {
      cache.i2c = connect;
      cache.level = level;
      cache.max_value = max;
      cache.supported = 1;
      attached = 1;
    } else {
      IOI2CInterfaceClose(connect, kNilOptions);
    }
  }
  IOObjectRelease(framebuffer);
  return attached;
}

static void remember_failure(CFAbsoluteTime now) {
  cache.supported = 0;
  cache.failures++;
  cache.next_probe = now + (cache.failures < 2 ? 2.0 : 15.0);
}

static void probe(CGDirectDisplayID id) {
  release_transport();
  int failures = cache.id == id ? cache.failures : 0;
  memset(&cache, 0, sizeof cache);
  cache.id = id;
  cache.ready = 1;
  cache.failures = failures;
  CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();

  if (CGDisplayIsBuiltin(id)) {
    cache.builtin = 1;
    double level = 0;
    if (builtin_get(id, &level)) {
      cache.supported = 1;
      cache.level = level;
      cache.failures = 0;
      cache.next_probe = now + 0.25;
    } else {
      remember_failure(now);
    }
    return;
  }

  if (av_attach(id)) {
    double level = 0;
    int max = 0;
    if (av_read_brightness(&level, &max)) {
      cache.supported = 1;
      cache.level = level;
      cache.max_value = max;
      cache.failures = 0;
      cache.next_probe = now + 2.0;
      return;
    }
    CFRelease(cache.av);
    cache.av = NULL;
  }
  if (i2c_attach(id)) {
    cache.failures = 0;
    cache.next_probe = now + 2.0;
    return;
  }
  remember_failure(now);
}

static void refresh(void) {
  watch_displays();
  CGDirectDisplayID id = cursor_display();
  if (atomic_exchange(&displays_changed, 0) || !cache.ready || cache.id != id) {
    probe(id);
    return;
  }
  CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
  if (now < cache.next_probe) return;

  if (cache.builtin) {
    double level = 0;
    if (builtin_get(cache.id, &level)) {
      cache.supported = 1;
      cache.level = level;
      cache.failures = 0;
      cache.next_probe = now + 0.25;
    } else {
      remember_failure(now);
    }
    return;
  }

  double level = 0;
  int max = 0;
  int ok = 0;
  if (cache.av) ok = av_read_brightness(&level, &max);
  else if (cache.i2c) ok = i2c_read_brightness(cache.i2c, &level, &max);
  else {
    probe(id);
    return;
  }
  if (!ok) {
    remember_failure(now);
    return;
  }
  cache.supported = 1;
  cache.level = level;
  cache.max_value = max;
  cache.failures = 0;
  cache.next_probe = now + 2.0;
}

static double clamp01(double level) {
  if (isnan(level) || level < 0) return 0;
  if (level > 1) return 1;
  return level;
}

// 0..1, or -1 when this display cannot change brightness.
double display_brightness(void) {
  refresh();
  return cache.supported ? cache.level : -1;
}

int display_set_brightness(double level) {
  level = clamp01(level);
  refresh();
  if (!cache.supported) return 0;
  int ok = 0;
  if (cache.builtin) ok = builtin_set(cache.id, level);
  else if (cache.av) ok = av_write_brightness(level);
  else if (cache.i2c) ok = i2c_write_brightness(cache.i2c, level);
  if (!ok) return 0;
  cache.level = level;
  cache.failures = 0;
  cache.next_probe = CFAbsoluteTimeGetCurrent() + (cache.builtin ? 0.4 : 1.5);
  return 1;
}

static AudioDeviceID default_output(void) {
  AudioDeviceID device = 0;
  UInt32 size = sizeof device;
  AudioObjectPropertyAddress address = {
      kAudioHardwarePropertyDefaultOutputDevice,
      kAudioObjectPropertyScopeGlobal,
      kAudioObjectPropertyElementMain,
  };
  if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0, NULL, &size, &device) != noErr) return 0;
  if (device == kAudioObjectUnknown) return 0;
  return device;
}

static int read_volume(AudioDeviceID device, AudioObjectPropertySelector selector, double *level) {
  AudioObjectPropertyAddress address = {selector, kAudioDevicePropertyScopeOutput, kAudioObjectPropertyElementMain};
  if (!AudioObjectHasProperty(device, &address)) return 0;
  Float32 value = 0;
  UInt32 size = sizeof value;
  if (AudioObjectGetPropertyData(device, &address, 0, NULL, &size, &value) != noErr) return 0;
  *level = value;
  return 1;
}

static int write_volume(AudioDeviceID device, AudioObjectPropertySelector selector, double level) {
  AudioObjectPropertyAddress address = {selector, kAudioDevicePropertyScopeOutput, kAudioObjectPropertyElementMain};
  if (!AudioObjectHasProperty(device, &address)) return 0;
  Float32 value = (Float32)level;
  return AudioObjectSetPropertyData(device, &address, 0, NULL, sizeof value, &value) == noErr;
}

static int output_is_muted(AudioDeviceID device) {
  AudioObjectPropertyAddress address = {kAudioDevicePropertyMute, kAudioDevicePropertyScopeOutput, kAudioObjectPropertyElementMain};
  if (!AudioObjectHasProperty(device, &address)) return 0;
  UInt32 muted = 0;
  UInt32 size = sizeof muted;
  if (AudioObjectGetPropertyData(device, &address, 0, NULL, &size, &muted) != noErr) return 0;
  return muted != 0;
}

static void unmute(AudioDeviceID device) {
  AudioObjectPropertyAddress address = {kAudioDevicePropertyMute, kAudioDevicePropertyScopeOutput, kAudioObjectPropertyElementMain};
  if (!AudioObjectHasProperty(device, &address)) return;
  UInt32 muted = 0;
  AudioObjectSetPropertyData(device, &address, 0, NULL, sizeof muted, &muted);
}

// 0..1, or -1 when there is no output device. A muted device reports 0.
double output_volume(void) {
  AudioDeviceID device = default_output();
  if (!device) return -1;
  if (output_is_muted(device)) return 0;
  double level = 0;
  if (!read_volume(device, 'vmvc', &level) && !read_volume(device, kAudioDevicePropertyVolumeScalar, &level)) return -1;
  return clamp01(level);
}

int output_set_volume(double level) {
  level = clamp01(level);
  AudioDeviceID device = default_output();
  if (!device) return 0;
  if (level > 0) unmute(device);
  if (write_volume(device, 'vmvc', level)) return 1;
  return write_volume(device, kAudioDevicePropertyVolumeScalar, level);
}
