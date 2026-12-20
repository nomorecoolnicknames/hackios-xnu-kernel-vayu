/*
 * libhakios.sensors.dylib, inserted into backboardd beside libhakios.dylib: the phone's motion and
 * light sensors to iOS, as virtual HID services of the event server that backboardd is.
 *
 * The samples are the kernel's (bsd/dev/vayu_ssc.c, boot-arg vayu_sensors_real=1): the accelerometer,
 * the gyroscope, the magnetometer, the ambient light and the proximity, each on its own node of
 * sys/vayu_ssc.h, with the mount matrix the sensors DSP published already applied to the
 * accelerometer and the gyroscope.
 * The switch is that same boot-arg -- without it this library says so once and creates nothing, so a
 * phone booted without the sensor streams behaves as it always did -- and sensors_hid=N narrows it:
 *
 *   sensors_hid=0           nothing (no service, no thread)
 *   als_hid=0               no ambient light
 *   prox_hid=0              no proximity
 *   accel_hid=0             no accelerometer (and so no autorotation from here)
 *   gyro_hid=0              no gyroscope
 *   mag_hid=0               no magnetometer
 *   prox_mask_near=N        the proximity mask for "near" (default 0x40, the Receiver bit)
 *
 * Why these services (iOS 16.5, iPhone10,3, 20F66; the evidence is in the task report):
 *
 *   accelerometer  Apple's vendor page 0xFF00 usage 3 is what backboardd's BKOrientationManager reads
 *                  for autorotation (and 0xFF0C usage 3 is one of CoreMotion's matches), event type
 *                  13. Values in g with Apple's sign: a phone lying face up reads -1 g on z, so the
 *                  kernel's Android-sign mm/s^2 are negated and divided by g.
 *   gyroscope      the same vendor page, usage 9, event type 20, rad/s (iokit/Kernel/arm/hid/
 *                  SweetHIDSensors.cpp of the iOS 27 tree of this project: "usage 9 the gyroscope",
 *                  "event type 20, in rad/s"). The kernel hands the DSP's own unit; it is divided by
 *                  1000 here, and the line that says so is logged once.
 *   magnetometer   HID Sensors page 0x20 usage 0x83 (kHIDUsage_Snsr_Orientation_Compass3D,
 *                  iokit/Kernel/hid/IOHIDUsageTables.h of the 8796 tree) and event type 21
 *                  (kIOHIDEventTypeCompass, iokit/Kernel/hid/IOHIDEventTypes.h), in the DSP's
 *                  microtesla as they come. No source in this project says which service iOS's
 *                  magnetometer handling matches -- SweetHIDSensors.cpp publishes page 0xFF00
 *                  usage 3 and usage 9 only -- so the standard sensor page is used and the run
 *                  logs what the event server says about the service. Its event constructor is
 *                  resolved at run time like the gyroscope's: without it no service is made.
 *   ambient light  HID Sensors page 0x20 usage 0x41 (kHIDUsage_Snsr_Light_AmbientLight): CoreBrightness
 *                  matches it, sets IOHIDALSContinuousMode and builds CBALSEvents out of type 12
 *                  events.
 *   proximity      vendor page 0xFF00 usage 8, event type 14, with Placement 1 (top) and NeedsHostState
 *                  false -- what backboardd's UI-sensor table asks for. BKHIDProximityEventProcessor
 *                  posts com.apple.backboard.hid.proximity from a non-zero detection mask, and
 *                  SpringBoard's SBProximityBacklightPolicy darkens the screen from there while a call
 *                  is up: that is how the screen goes off at the ear, the way iOS does it.
 *
 * Autorotation has a second path for a tree where CoreMotion does not read our service: the
 * orientation worked out here (a 20-degree window either side of a diagonal, a 300 ms dwell) is
 * handed to BKOrientationManager's -updateDeviceOrientation:changeSource:. None answering is said
 * once and that path stays off.
 *
 * The pedometer is the kernel's too (/dev/vayu-steps, counted from the accelerometer there), but
 * this tree has no verified HID usage or event type for step counts, so none is published here: the
 * node is what a shim with that evidence would read.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

extern const char *getprogname(void);

static void
say(const char *format, ...)
{
	char line[320];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = (int)sizeof(line) - 1;
	}
	write(2, line, (size_t)n);
}

/* ---- the HID event system, as much of it as is used (no header for it in the iOS SDK) ---------- */

typedef struct __IOHIDEvent *IOHIDEventRef;
typedef struct __IOHIDEventSystemClient *IOHIDEventSystemClientRef;
typedef struct __IOHIDServiceClient *IOHIDServiceClientRef;

struct virtual_service_callbacks {
	uint64_t version;               /* 2 */
	void (*notification)(void *target, void *refcon, IOHIDServiceClientRef service, uint32_t type, CFDictionaryRef property);
	Boolean (*setProperty)(void *target, void *refcon, IOHIDServiceClientRef service, CFStringRef key, CFTypeRef value);
	CFTypeRef (*copyProperty)(void *target, void *refcon, IOHIDServiceClientRef service, CFStringRef key);
	IOHIDEventRef (*copyEvent)(void *target, void *refcon, IOHIDServiceClientRef service, uint32_t type, IOHIDEventRef matching, uint32_t options);
	int (*setOutputEvent)(void *target, void *refcon, IOHIDServiceClientRef service, IOHIDEventRef event);
	CFTypeRef (*copyMatchingEvent)(void *target, void *refcon, IOHIDServiceClientRef service, CFDictionaryRef matching);
};

extern IOHIDEventSystemClientRef IOHIDEventSystemClientCreateWithType(CFAllocatorRef allocator, int type, CFDictionaryRef attributes);
extern void IOHIDEventSystemClientScheduleWithDispatchQueue(IOHIDEventSystemClientRef client, dispatch_queue_t queue);
extern IOHIDServiceClientRef IOHIDVirtualServiceClientCreateWithCallbacks(IOHIDEventSystemClientRef client, CFDictionaryRef attributes,
    const struct virtual_service_callbacks *callbacks, void *target, void *refcon);
extern Boolean IOHIDVirtualServiceClientRemove(IOHIDServiceClientRef service);
extern Boolean IOHIDVirtualServiceClientDispatchEvent(IOHIDServiceClientRef service, IOHIDEventRef event);
extern IOHIDEventRef IOHIDEventCreateAccelerometerEvent(CFAllocatorRef allocator, uint64_t time, double x, double y, double z,
    uint32_t options);
extern IOHIDEventRef IOHIDEventCreateAmbientLightSensorEvent(CFAllocatorRef allocator, uint64_t time, uint32_t lux, uint32_t options);
extern IOHIDEventRef IOHIDEventCreateProximtyEvent(CFAllocatorRef allocator, uint64_t time, uint32_t mask, uint32_t options);
extern void IOHIDEventSetIntegerValue(IOHIDEventRef event, uint32_t field, CFIndex value);

/* The gyroscope's and the magnetometer's constructors are resolved at run time: a tree without one
 * must lose one service, not the whole library (an unresolved symbol would make backboardd fail to
 * load it). */
typedef IOHIDEventRef (*gyro_event_fn)(CFAllocatorRef allocator, uint64_t time, double x, double y, double z, uint32_t options);
typedef IOHIDEventRef (*compass_event_fn)(CFAllocatorRef allocator, uint64_t time, double x, double y, double z, uint32_t options);

#define HID_CLIENT_SIMPLE               4       /* a client that only sends */
#define HID_CLIENT_RATE_CONTROLLED      3
#define FIELD_IS_BUILT_IN               0x4
#define EVENT_TYPE_ACCEL                13      /* kIOHIDEventTypeAccelerometer */
#define EVENT_TYPE_GYRO                 20      /* kIOHIDEventTypeGyro */
#define EVENT_TYPE_COMPASS              21      /* kIOHIDEventTypeCompass */
#define EVENT_TYPE_ALS                  12      /* kIOHIDEventTypeAmbientLightSensor */
#define EVENT_TYPE_PROXIMITY            14      /* kIOHIDEventTypeProximity */

#define HID_PAGE_SENSOR                 0x20    /* kHIDPage_Sensor */
#define HID_USAGE_AMBIENT_LIGHT         0x41    /* kHIDUsage_Snsr_Light_AmbientLight */
#define HID_PAGE_APPLE_VENDOR           0xff00
#define HID_PAGE_APPLE_MOTION           0xff0c  /* one of CoreMotion's matches */
#define HID_USAGE_ACCELEROMETER         3
#define HID_USAGE_APPLE_PROXIMITY       8
#define HID_USAGE_GYRO                  9
#define HID_USAGE_COMPASS_3D            0x83    /* kHIDUsage_Snsr_Orientation_Compass3D */

#define STANDARD_GRAVITY_MM             9806.65

/* ---- the kernel's nodes (sys/vayu_ssc.h) ------------------------------------------------------ */

#define VAYU_MOTION_DEVICE      "/dev/vayu-motion"
#define VAYU_ALS_DEVICE         "/dev/vayu-als"
#define VAYU_PROX_DEVICE        "/dev/vayu-prox"
#define VAYU_GYRO_DEVICE        "/dev/vayu-gyro"
#define VAYU_MAG_DEVICE         "/dev/vayu-mag"

#define VAYU_ALS_VERSION        1
struct vayu_als {
	uint32_t version, seq;
	int32_t lux_milli;
	uint32_t age_ms;
};

#define VAYU_PROX_VERSION       1
struct vayu_prox {
	uint32_t version, seq;
	int32_t near;                   /* 1 near, 0 far, -1 unknown */
	int32_t distance;
	uint32_t age_ms;
};

#define VAYU_GYRO_VERSION       1
struct vayu_gyro {
	uint32_t version, seq;
	int32_t gyro_milli[3];
	uint32_t age_ms;
};

#define VAYU_MAG_VERSION        1
struct vayu_mag {
	uint32_t version, seq;
	int32_t mag_ut[3];              /* microtesla, in the DSP's frame */
	uint32_t age_ms;
};

/* /dev/vayu-motion v3; the first fields are v1 and stay where they were. */
#define VAYU_MOTION_VERSION     3
struct vayu_motion {
	uint32_t version, seq;
	int32_t accel_mm_s2[3];
	uint32_t age_ms;
	uint32_t light_seq;
	int32_t lux_milli;
	uint32_t light_age_ms;
	uint32_t prox_seq;
	int32_t prox_near;
	int32_t prox_distance;
	uint32_t prox_age_ms;
	int32_t accel_board_mm_s2[3];
	uint32_t gyro_seq;
	int32_t gyro_milli[3];
	uint32_t gyro_age_ms;
	uint32_t mag_seq;
	int32_t mag_ut[3];
	uint32_t mag_age_ms;
	uint32_t step_seq;
	uint32_t steps;
	uint32_t step_cadence_spm;
	uint32_t step_distance_mm;
	uint32_t step_age_ms;
	uint32_t orientation;
	int32_t off_axis_permille;
	uint32_t orientation_seq;
};

/* The v1 prefix, for a kernel that has not been given vayu_sensors_real. */
struct vayu_motion_v1 {
	uint32_t version, seq;
	int32_t accel_mm_s2[3];
	uint32_t age_ms;
};

/* ---- what the run needs to know ----------------------------------------------------------------- */

static mach_timebase_info_data_t timebase;
static uint32_t prox_near_mask = 0x40;  /* Apple's Receiver bit (see send_prox) */
static bool want_accel, want_gyro, want_mag, want_als, want_prox;
static gyro_event_fn gyro_event_create;
static compass_event_fn compass_event_create;

static uint64_t
micros(uint64_t absolute)
{
	return absolute * timebase.numer / timebase.denom / 1000;
}

static CFNumberRef
number(int value)
{
	return CFNumberCreate(NULL, kCFNumberIntType, &value);
}

static bool
cf_bool(CFTypeRef value)
{
	if (value == NULL) {
		return false;
	}
	if (CFGetTypeID(value) == CFBooleanGetTypeID()) {
		return CFBooleanGetValue(value);
	}
	if (CFGetTypeID(value) == CFNumberGetTypeID()) {
		int n = 0;

		CFNumberGetValue(value, kCFNumberIntType, &n);
		return n != 0;
	}
	return false;
}

/* ---- one virtual service ------------------------------------------------------------------------ */

struct service {
	CFMutableDictionaryRef properties;
	volatile bool opened;           /* the event server set DeviceOpenedByEventSystem */
	volatile bool continuous;       /* iOS set IOHIDALSContinuousMode (ambient light only) */
	volatile double interval_us;    /* ReportInterval, from the event server; 0 = not said */
	IOHIDEventRef last_event;       /* the latest event sent, retained: copyEvent hands it back */
	pthread_mutex_t lock;           /* last_event */
};

static CFTypeRef
service_copy_property(__unused void *target, void *refcon, __unused IOHIDServiceClientRef service, CFStringRef key)
{
	CFTypeRef value = CFDictionaryGetValue(((struct service *)refcon)->properties, key);

	return value ? CFRetain(value) : NULL;
}

/* What the event server tells a service: opened; how often it wants samples; the ALS and proximity
 * knobs iOS sets. All of them are logged (the first ones only; it repeats), the two that change what
 * is sent are acted on. */
static Boolean
service_set_property(__unused void *target, void *refcon, __unused IOHIDServiceClientRef service, CFStringRef key,
    CFTypeRef value)
{
	struct service *made = refcon;
	static unsigned told;
	char name[96] = "?";
	char text[160] = "?";
	CFStringRef description;

	if (key == NULL || value == NULL) {
		return true;
	}
	if (CFEqual(key, CFSTR("DeviceOpenedByEventSystem"))) {
		if (cf_bool(value)) {
			made->opened = true;
		}
	} else if (CFEqual(key, CFSTR("ReportInterval")) && CFGetTypeID(value) == CFNumberGetTypeID()) {
		double interval = 0;

		CFNumberGetValue(value, kCFNumberDoubleType, &interval);
		if (interval > 0) {
			made->interval_us = interval;
		}
	} else if (CFEqual(key, CFSTR("IOHIDALSContinuousMode"))) {
		made->continuous = cf_bool(value);
	}
	if (told++ < 60) {
		CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
		description = CFCopyDescription(value);
		if (description != NULL) {
			CFStringGetCString(description, text, sizeof(text), kCFStringEncodingUTF8);
			CFRelease(description);
		}
		say("hakios: sensors: the event server sets \"%s\" = %s\n", name, text);
	}
	return true;
}

/*
 * IOHIDServiceClientCopyEvent: CoreBrightness asks a service for its current event of a type (the
 * ambient-light one) instead of waiting for the next, and backboardd's proximity wrapper does the
 * same. Handing back the last event sent makes the first decision immediate.
 */
static IOHIDEventRef
service_copy_event(__unused void *target, void *refcon, __unused IOHIDServiceClientRef service, uint32_t type,
    __unused IOHIDEventRef matching, __unused uint32_t options)
{
	struct service *made = refcon;
	IOHIDEventRef event = NULL;

	if (type != EVENT_TYPE_ALS && type != EVENT_TYPE_PROXIMITY && type != EVENT_TYPE_COMPASS) {
		return NULL;
	}
	pthread_mutex_lock(&made->lock);
	if (made->last_event != NULL) {
		event = (IOHIDEventRef)CFRetain(made->last_event);
	}
	pthread_mutex_unlock(&made->lock);
	return event;
}

static void
service_notification(__unused void *target, __unused void *refcon, __unused IOHIDServiceClientRef service,
    __unused uint32_t type, __unused CFDictionaryRef property)
{
}

static const struct virtual_service_callbacks service_callbacks = {
	.version = 2, .notification = service_notification, .setProperty = service_set_property,
	.copyProperty = service_copy_property, .copyEvent = service_copy_event,
};

static void
service_sent(struct service *made, IOHIDEventRef event)
{
	pthread_mutex_lock(&made->lock);
	if (made->last_event != NULL) {
		CFRelease(made->last_event);
	}
	made->last_event = (IOHIDEventRef)CFRetain(event);
	pthread_mutex_unlock(&made->lock);
}

/* A built-in HID service with one usage (and that usage as its device pair), made again until the
 * event server has opened it -- as inject.c's and motion.c's make_service do. */
static IOHIDServiceClientRef
make_service(IOHIDEventSystemClientRef client, struct service *made, const char *product, int page, int usage,
    CFDictionaryRef extra)
{
	IOHIDServiceClientRef service = NULL;
	CFMutableDictionaryRef properties = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFMutableDictionaryRef pair = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFStringRef name = CFStringCreateWithCString(NULL, product, kCFStringEncodingUTF8);
	CFNumberRef page_number = number(page), usage_number = number(usage), zero = number(0);
	CFArrayRef pairs;

	made->properties = properties;
	pthread_mutex_init(&made->lock, NULL);
	CFDictionarySetValue(pair, CFSTR("DeviceUsagePage"), page_number);
	CFDictionarySetValue(pair, CFSTR("DeviceUsage"), usage_number);
	pairs = CFArrayCreate(NULL, (const void **)&pair, 1, &kCFTypeArrayCallBacks);
	CFDictionarySetValue(properties, CFSTR("PrimaryUsagePage"), page_number);
	CFDictionarySetValue(properties, CFSTR("PrimaryUsage"), usage_number);
	CFDictionarySetValue(properties, CFSTR("DeviceUsagePage"), page_number);
	CFDictionarySetValue(properties, CFSTR("DeviceUsage"), usage_number);
	CFDictionarySetValue(properties, CFSTR("DeviceUsagePairs"), pairs);
	CFDictionarySetValue(properties, CFSTR("Built-In"), kCFBooleanTrue);
	CFDictionarySetValue(properties, CFSTR("Transport"), CFSTR("SPI"));
	CFDictionarySetValue(properties, CFSTR("Manufacturer"), CFSTR("hakios"));
	CFDictionarySetValue(properties, CFSTR("Product"), name);
	CFDictionarySetValue(properties, CFSTR("VendorID"), zero);
	CFDictionarySetValue(properties, CFSTR("ProductID"), zero);
	if (extra != NULL) {
		CFIndex i, n = CFDictionaryGetCount(extra);
		const void **keys = calloc((size_t)n, sizeof(*keys)), **values = calloc((size_t)n, sizeof(*values));

		if (keys != NULL && values != NULL) {
			CFDictionaryGetKeysAndValues(extra, keys, values);
			for (i = 0; i < n; i++) {
				CFDictionarySetValue(properties, keys[i], values[i]);
			}
		}
		free(keys);
		free(values);
	}
	CFRelease(pairs);
	CFRelease(pair);
	CFRelease(name);
	CFRelease(page_number);
	CFRelease(usage_number);
	CFRelease(zero);
	for (int attempt = 1; attempt <= 20; attempt++) {
		made->opened = false;
		service = IOHIDVirtualServiceClientCreateWithCallbacks(client, properties, &service_callbacks, NULL, made);
		if (service == NULL) {
			break;
		}
		for (int tenths = 0; tenths < 20 && !made->opened; tenths++) {
			usleep(100000);
		}
		if (made->opened) {
			break;
		}
		say("hakios: sensors: the event server has not opened \"%s\" (attempt %d): making it again\n",
		    product, attempt);
		IOHIDVirtualServiceClientRemove(service);
		CFRelease(service);
		service = NULL;
	}
	return service;
}

/* The properties only the proximity service carries: iOS looks at both before it uses it. */
static CFMutableDictionaryRef
proximity_extras(void)
{
	CFMutableDictionaryRef extra = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFNumberRef one = number(1);

	/* backboardd's UI-sensor wrapper block: "Placement" intValue must be 1 (the top placement) or
	 * the service is logged as "not top placement" and no wrapper is made; "NeedsHostState" false
	 * picks BKHIDUIDiscreteProximityServiceWrapper (the sensor reports by itself, by events). */
	CFDictionarySetValue(extra, CFSTR("Placement"), one);
	CFDictionarySetValue(extra, CFSTR("NeedsHostState"), kCFBooleanFalse);
	CFRelease(one);
	return extra;
}

/* ---- what is sent ------------------------------------------------------------------------------- */

static void
send_accel(struct service *made, IOHIDServiceClientRef service, int32_t mm[3], uint64_t now)
{
	/* g, Apple's sign: a phone lying face up reads -1 g on z (the sensor core's Android frame is
	 * +1 g), so all three are negated. */
	double x = -mm[0] / STANDARD_GRAVITY_MM, y = -mm[1] / STANDARD_GRAVITY_MM, z = -mm[2] / STANDARD_GRAVITY_MM;
	IOHIDEventRef event = IOHIDEventCreateAccelerometerEvent(NULL, now, x, y, z, 0);

	if (event == NULL) {
		return;
	}
	IOHIDEventSetIntegerValue(event, FIELD_IS_BUILT_IN, 1);
	IOHIDVirtualServiceClientDispatchEvent(service, event);
	service_sent(made, event);
	CFRelease(event);
}

static void
send_gyro(struct service *made, IOHIDServiceClientRef service, int32_t milli[3], uint64_t now)
{
	IOHIDEventRef event;

	if (gyro_event_create == NULL) {
		return;
	}
	/* rad/s: the kernel hands the DSP's thousandths of its rate unit unchanged. */
	event = gyro_event_create(NULL, now, milli[0] / 1000.0, milli[1] / 1000.0, milli[2] / 1000.0, 0);
	if (event == NULL) {
		return;
	}
	IOHIDEventSetIntegerValue(event, FIELD_IS_BUILT_IN, 1);
	IOHIDVirtualServiceClientDispatchEvent(service, event);
	service_sent(made, event);
	CFRelease(event);
}

static void
send_mag(struct service *made, IOHIDServiceClientRef service, int32_t ut[3], uint64_t now)
{
	IOHIDEventRef event;

	if (compass_event_create == NULL) {
		return;
	}
	/* microtesla, the unit the DSP published the field in (sys/vayu_ssc.h: struct vayu_mag). */
	event = compass_event_create(NULL, now, ut[0], ut[1], ut[2], 0);
	if (event == NULL) {
		return;
	}
	IOHIDEventSetIntegerValue(event, FIELD_IS_BUILT_IN, 1);
	IOHIDVirtualServiceClientDispatchEvent(service, event);
	service_sent(made, event);
	CFRelease(event);
}

static void
send_als(struct service *made, IOHIDServiceClientRef service, int32_t lux_milli, uint64_t now)
{
	uint32_t lux = lux_milli <= 0 ? 0 : (uint32_t)((lux_milli + 500) / 1000);
	IOHIDEventRef event = IOHIDEventCreateAmbientLightSensorEvent(NULL, now, lux, 0);

	if (event == NULL) {
		return;
	}
	IOHIDEventSetIntegerValue(event, FIELD_IS_BUILT_IN, 1);
	IOHIDVirtualServiceClientDispatchEvent(service, event);
	service_sent(made, event);
	CFRelease(event);
}

/*
 * The proximity detection mask is Apple's: backboardd's _BKSNSStringFromIOHIDProximityDetectionMask
 * names the bits (1 LargeBodyContact, 2 LargeBodyFarField, 4 IrregularObjects, 8 EdgeStraddling, 16
 * FlatFingerClasp, 32 FingerTouch, 64 Receiver, 128 SmallObjectsHovering, 256 ReceiverCrude, 512
 * ReceiverMonitoring, 1024 ReceiverCrudeMonitoring), and BKHIDProximityEventProcessor posts the
 * Receiver bit on to clients: "near" is 0x40, "far" is 0. Any non-zero mask means object-within-
 * proximity to it, so the bit choice only decides what clients see. prox_mask_near=N overrides 0x40
 * on the bench.
 */
static void
send_prox(struct service *made, IOHIDServiceClientRef service, bool near, int32_t distance, uint64_t now)
{
	uint32_t mask = near ? prox_near_mask : 0x0;
	IOHIDEventRef event = IOHIDEventCreateProximtyEvent(NULL, now, mask, 0);

	if (event == NULL) {
		return;
	}
	IOHIDEventSetIntegerValue(event, FIELD_IS_BUILT_IN, 1);
	IOHIDVirtualServiceClientDispatchEvent(service, event);
	service_sent(made, event);
	CFRelease(event);
	say("hakios: sensors: proximity %s (mask %#x, distance %d)\n", near ? "NEAR" : "far", mask, distance);
}

/* ---- the second autorotation path: backboardd's own orientation manager -------------------------- */

/* UIDeviceOrientation, as the kernel publishes it (sys/vayu_ssc.h). */
static void
motion_set_orientation(uint32_t orientation)
{
	static id manager;
	static bool looked;
	SEL update = sel_registerName("updateDeviceOrientation:changeSource:");

	if (!looked) {
		Class cls = objc_getClass("BKOrientationManager");
		static const char *const getters[] = {
			"sharedInstance", "sharedManager", "defaultManager", "sharedOrientationManager"
		};

		looked = true;
		for (unsigned i = 0; cls != Nil && manager == nil && i < sizeof(getters) / sizeof(getters[0]); i++) {
			SEL getter = sel_registerName(getters[i]);

			if (class_getClassMethod(cls, getter) != NULL) {
				manager = ((id (*)(id, SEL))objc_msgSend)((id)cls, getter);
				say("hakios: sensors: BKOrientationManager +%s: %p\n", getters[i], (void *)manager);
			}
		}
		if (manager == nil || !class_respondsToSelector(object_getClass(manager), update)) {
			say("hakios: sensors: no BKOrientationManager instance to tell (class %p): "
			    "the orientation fallback is off\n", (void *)cls);
			manager = nil;
		}
	}
	if (manager != nil) {
		((void (*)(id, SEL, long, long))objc_msgSend)(manager, update, (long)orientation, 0);
	}
}

/* ---- the run ------------------------------------------------------------------------------------ */

struct run {
	struct service accel, accel_motion, gyro, mag, als, prox;
	IOHIDServiceClientRef accel_service, accel_motion_service, gyro_service, mag_service, als_service, prox_service;
	int motion_fd, als_fd, prox_fd, gyro_fd, mag_fd;
	bool motion_v3;
};

static struct run run;

static int
wait_device(const char *device, unsigned tries)
{
	int fd = -1;

	for (unsigned waited = 0; waited < tries; waited++) {
		if ((fd = open(device, O_RDONLY)) >= 0) {
			return fd;
		}
		if (waited == 0) {
			say("hakios: sensors: %s: %s; trying every 2 s\n", device, strerror(errno));
		}
		sleep(2);
	}
	say("hakios: sensors: %s never came\n", device);
	return -1;
}

static void
probe_motion_v3(struct run *r)
{
	struct vayu_motion probe;

	r->motion_v3 = read(r->motion_fd, &probe, sizeof(probe)) == (ssize_t)sizeof(probe) &&
	    probe.version >= VAYU_MOTION_VERSION;
	if (!r->motion_v3) {
		say("hakios: sensors: %s is not v%d; the accelerometer's orientation "
		    "fallback stays off and the samples come from the v1 prefix\n",
		    VAYU_MOTION_DEVICE, VAYU_MOTION_VERSION);
	}
}

static void
try_reopen_missing(struct run *r)
{
	if (want_accel && r->motion_fd < 0) {
		r->motion_fd = open(VAYU_MOTION_DEVICE, O_RDONLY);
		if (r->motion_fd >= 0) {
			probe_motion_v3(r);
			say("hakios: sensors: %s opened (motion v%d)\n", VAYU_MOTION_DEVICE, r->motion_v3 ? 3 : 1);
		}
	}
	if (want_gyro && r->gyro_fd < 0) {
		r->gyro_fd = open(VAYU_GYRO_DEVICE, O_RDONLY);
		if (r->gyro_fd >= 0) {
			say("hakios: sensors: %s opened\n", VAYU_GYRO_DEVICE);
		}
	}
	if (want_mag && r->mag_fd < 0) {
		r->mag_fd = open(VAYU_MAG_DEVICE, O_RDONLY);
		if (r->mag_fd >= 0) {
			say("hakios: sensors: %s opened\n", VAYU_MAG_DEVICE);
		}
	}
	if (want_als && r->als_fd < 0) {
		r->als_fd = open(VAYU_ALS_DEVICE, O_RDONLY);
		if (r->als_fd >= 0) {
			say("hakios: sensors: %s opened\n", VAYU_ALS_DEVICE);
		}
	}
	if (want_prox && r->prox_fd < 0) {
		r->prox_fd = open(VAYU_PROX_DEVICE, O_RDONLY);
		if (r->prox_fd >= 0) {
			say("hakios: sensors: %s opened\n", VAYU_PROX_DEVICE);
		}
	}
}

static void
sensors_run(struct run *r, IOHIDEventSystemClientRef client)
{
	struct vayu_motion m;
	struct vayu_als a;
	struct vayu_prox p;
	struct vayu_gyro g;
	struct vayu_mag mg;
	uint32_t last_accel_seq = 0, last_gyro_seq = 0, last_mag_seq = 0, last_als_seq = 0, last_prox_seq = 0,
	    last_orient_seq = 0;
	int32_t last_near = -1;
	uint64_t last_als_at = 0, last_accel_at = 0, last_shown = 0, last_reopen_at = 0;
	unsigned shown = 0;
	CFMutableDictionaryRef extra = proximity_extras();

	if (want_accel) {
		r->accel_service = make_service(client, &r->accel, "Hakios accelerometer", HID_PAGE_APPLE_VENDOR,
		    HID_USAGE_ACCELEROMETER, NULL);
		r->accel_motion_service = make_service(client, &r->accel_motion, "Hakios motion accel",
		    HID_PAGE_APPLE_MOTION, HID_USAGE_ACCELEROMETER, NULL);
	}
	if (want_gyro) {
		r->gyro_service = make_service(client, &r->gyro, "Hakios gyroscope", HID_PAGE_APPLE_VENDOR,
		    HID_USAGE_GYRO, NULL);
	}
	if (want_mag) {
		r->mag_service = make_service(client, &r->mag, "Hakios magnetometer", HID_PAGE_SENSOR,
		    HID_USAGE_COMPASS_3D, NULL);
	}
	if (want_als) {
		r->als_service = make_service(client, &r->als, "Hakios ambient light", HID_PAGE_SENSOR,
		    HID_USAGE_AMBIENT_LIGHT, NULL);
	}
	if (want_prox) {
		r->prox_service = make_service(client, &r->prox, "Hakios proximity", HID_PAGE_APPLE_VENDOR,
		    HID_USAGE_APPLE_PROXIMITY, extra);
	}
	CFRelease(extra);
	say("hakios: sensors: services %p/%p (accel 0x%x/%d) %p (gyro 0x%x/%d) %p (magnetometer 0x%x/0x%x) "
	    "%p (ALS 0x%x/0x%x) %p (proximity 0x%x/%d), motion v%d\n", (void *)r->accel_service,
	    (void *)r->accel_motion_service, HID_PAGE_APPLE_VENDOR, HID_USAGE_ACCELEROMETER,
	    (void *)r->gyro_service, HID_PAGE_APPLE_VENDOR, HID_USAGE_GYRO, (void *)r->mag_service,
	    HID_PAGE_SENSOR, HID_USAGE_COMPASS_3D, (void *)r->als_service, HID_PAGE_SENSOR,
	    HID_USAGE_AMBIENT_LIGHT, (void *)r->prox_service, HID_PAGE_APPLE_VENDOR,
	    HID_USAGE_APPLE_PROXIMITY, r->motion_v3 ? 3 : 1);

	for (;;) {
		uint64_t now = mach_absolute_time(), now_us = micros(now);
		ssize_t got;

		if (last_reopen_at == 0 || now_us - last_reopen_at >= 5000000ULL) {
			last_reopen_at = now_us;
			try_reopen_missing(r);
		}
		if (r->motion_fd >= 0) {
			if (r->motion_v3) {
				float interval;
				uint32_t seq;
				int32_t accel[3];

				got = read(r->motion_fd, &m, sizeof(m));
				if (got == (ssize_t)sizeof(m) && m.version == VAYU_MOTION_VERSION) {
					/* The board's own axes when the DSP published a mount matrix, the chip's
					 * otherwise: what autorotation wants either way. */
					bool board = m.accel_board_mm_s2[0] != 0 || m.accel_board_mm_s2[1] != 0 ||
					    m.accel_board_mm_s2[2] != 0;
					const int32_t *from = board ? m.accel_board_mm_s2 : m.accel_mm_s2;

					accel[0] = from[0];
					accel[1] = from[1];
					accel[2] = from[2];
					seq = m.seq;
					interval = r->accel.interval_us > 0 ? (float)r->accel.interval_us : 20000.0f;
					if (interval < 10000.0f) {
						interval = 10000.0f;
					}
					if (interval > 200000.0f) {
						interval = 200000.0f;
					}
					if (seq != 0 && seq != last_accel_seq &&
					    (last_accel_at == 0 || now_us - last_accel_at >= (uint64_t)interval)) {
						last_accel_seq = seq;
						last_accel_at = now_us;
						if (r->accel_service != NULL) {
							send_accel(&r->accel, r->accel_service, accel, now);
						}
						if (r->accel_motion_service != NULL) {
							send_accel(&r->accel_motion, r->accel_motion_service, accel, now);
						}
					}
					if (m.orientation_seq != last_orient_seq && m.orientation != 0) {
						last_orient_seq = m.orientation_seq;
						motion_set_orientation(m.orientation);
					}
					if (shown < 5 || now_us - last_shown >= 30000000) {
						shown++;
						last_shown = now_us;
						say("hakios: sensors: accel #%u: %d %d %d mm/s2 (age %u ms) -> "
						    "orientation %u; steps %u, %u spm, %u mm; gyro #%u, mag #%u\n",
						    m.seq, accel[0], accel[1], accel[2], m.age_ms, m.orientation,
						    m.steps, m.step_cadence_spm, m.step_distance_mm, m.gyro_seq,
						    m.mag_seq);
					}
				}
			} else {
				struct vayu_motion_v1 m1;

				if (read(r->motion_fd, &m1, sizeof(m1)) == (ssize_t)sizeof(m1) &&
				    m1.version >= 1 && m1.seq != last_accel_seq) {
					last_accel_seq = m1.seq;
					if (r->accel_service != NULL) {
						send_accel(&r->accel, r->accel_service, m1.accel_mm_s2, now);
					}
					if (r->accel_motion_service != NULL) {
						send_accel(&r->accel_motion, r->accel_motion_service,
						    m1.accel_mm_s2, now);
					}
				}
			}
		}
		if (r->gyro_fd >= 0 && r->gyro_service != NULL) {
			if (read(r->gyro_fd, &g, sizeof(g)) == (ssize_t)sizeof(g) && g.version == VAYU_GYRO_VERSION &&
			    g.seq != 0 && g.seq != last_gyro_seq) {
				last_gyro_seq = g.seq;
				send_gyro(&r->gyro, r->gyro_service, g.gyro_milli, now);
			}
		}
		if (r->mag_fd >= 0 && r->mag_service != NULL) {
			if (read(r->mag_fd, &mg, sizeof(mg)) == (ssize_t)sizeof(mg) && mg.version == VAYU_MAG_VERSION &&
			    mg.seq != 0 && mg.seq != last_mag_seq) {
				last_mag_seq = mg.seq;
				send_mag(&r->mag, r->mag_service, mg.mag_ut, now);
			}
		}
		if (r->als_fd >= 0 && r->als_service != NULL) {
			if (read(r->als_fd, &a, sizeof(a)) == (ssize_t)sizeof(a) && a.version == VAYU_ALS_VERSION &&
			    a.seq != 0 && a.seq != last_als_seq) {
				double interval = r->als.interval_us > 0 ? r->als.interval_us : 200000;

				last_als_seq = a.seq;
				if (interval < 10000) {
					interval = 10000;
				}
				if (interval > 1000000) {
					interval = 1000000;
				}
				if (now_us - last_als_at >= (uint64_t)interval) {
					last_als_at = now_us;
					send_als(&r->als, r->als_service, a.lux_milli, now);
				}
			}
		}
		if (r->prox_fd >= 0 && r->prox_service != NULL) {
			if (read(r->prox_fd, &p, sizeof(p)) == (ssize_t)sizeof(p) && p.version == VAYU_PROX_VERSION &&
			    p.seq != 0 && p.seq != last_prox_seq) {
				last_prox_seq = p.seq;
				if (p.near >= 0 && p.near != last_near) {
					last_near = p.near;
					send_prox(&r->prox, r->prox_service, p.near == 1, p.distance, now);
				}
			}
		}
		usleep(20000);
	}
}

/* ---- the thread --------------------------------------------------------------------------------- */

static void *
sensors_thread(void *arg __unused)
{
	static const int types[] = { HID_CLIENT_SIMPLE, HID_CLIENT_RATE_CONTROLLED };
	struct run *r = &run;
	IOHIDEventSystemClientRef client = NULL;
	unsigned other_tries;

	r->motion_fd = -1;
	r->als_fd = -1;
	r->prox_fd = -1;
	r->gyro_fd = -1;
	r->mag_fd = -1;
	pthread_setname_np("hakios sensors");
	mach_timebase_info(&timebase);
	sleep(3);                       /* libhakios's input thread makes its services first */
	if (want_accel) {
		r->motion_fd = wait_device(VAYU_MOTION_DEVICE, 90);
		if (r->motion_fd >= 0) {
			probe_motion_v3(r);
		}
	}
	other_tries = r->motion_fd >= 0 ? 5 : 1;
	if (want_gyro) {
		r->gyro_fd = wait_device(VAYU_GYRO_DEVICE, other_tries);
	}
	if (want_mag) {
		r->mag_fd = wait_device(VAYU_MAG_DEVICE, other_tries);
	}
	if (want_als) {
		r->als_fd = wait_device(VAYU_ALS_DEVICE, other_tries);
	}
	if (want_prox) {
		r->prox_fd = wait_device(VAYU_PROX_DEVICE, other_tries);
	}
	if (!want_accel && !want_gyro && !want_mag && !want_als && !want_prox) {
		return NULL;
	}
	for (unsigned i = 0; client == NULL && i < sizeof(types) / sizeof(types[0]); i++) {
		client = IOHIDEventSystemClientCreateWithType(NULL, types[i], NULL);
	}
	if (client == NULL) {
		say("hakios: sensors: no HID client\n");
		return NULL;
	}
	IOHIDEventSystemClientScheduleWithDispatchQueue(client, dispatch_queue_create("hakios.sensors", NULL));
	sensors_run(r, client);
	return NULL;
}

/* ---- the switch ---------------------------------------------------------------------------------- */

static int
boot_arg(const char *arguments, const char *name, int fallback)
{
	const char *option = arguments;
	size_t length = strlen(name);

	while ((option = strstr(option, name)) != NULL) {
		if (option == arguments || option[-1] == ' ' || option[-1] == '\t') {
			char *end = NULL;
			long v = strtol(option + length, &end, 0);

			if (end > option + length) {
				return (int)v;
			}
		}
		option += length;
	}
	return fallback;
}

__attribute__((constructor))
static void
sensors_start(void)
{
	char arguments[8192] = "";
	size_t size = sizeof(arguments) - 1;
	pthread_t thread;

	if (strcmp(getprogname(), "backboardd") != 0) {
		return;
	}
	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0) {
		return;                 /* the sensor streams are off: not a service, not a thread */
	}
	arguments[size < sizeof(arguments) ? size : sizeof(arguments) - 1] = 0;
	if (boot_arg(arguments, "vayu_sensors_real=", 0) == 0) {
		return;                 /* the sensor streams are off: not a service, not a thread */
	}
	want_accel = boot_arg(arguments, "accel_hid=", 1) != 0;
	want_gyro = boot_arg(arguments, "gyro_hid=", 1) != 0;
	want_mag = boot_arg(arguments, "mag_hid=", 1) != 0;
	want_als = boot_arg(arguments, "als_hid=", 1) != 0;
	want_prox = boot_arg(arguments, "prox_hid=", 1) != 0;
	if (boot_arg(arguments, "sensors_hid=", 1) == 0) {
		want_accel = want_gyro = want_mag = want_als = want_prox = false;
	}
	{
		unsigned long mask = (unsigned long)boot_arg(arguments, "prox_mask_near=", 0x40);

		if (mask != 0 && mask <= 0xffff) {
			prox_near_mask = (uint32_t)mask;
		}
	}
	gyro_event_create = (gyro_event_fn)dlsym(RTLD_DEFAULT, "IOHIDEventCreateGyroEvent");
	if (want_gyro && gyro_event_create == NULL) {
		say("hakios: sensors: no IOHIDEventCreateGyroEvent in this backboardd: no gyroscope service\n");
		want_gyro = false;
	}
	compass_event_create = (compass_event_fn)dlsym(RTLD_DEFAULT, "IOHIDEventCreateCompassEvent");
	if (want_mag && compass_event_create == NULL) {
		say("hakios: sensors: no IOHIDEventCreateCompassEvent in this backboardd: no magnetometer "
		    "service\n");
		want_mag = false;
	}
	say("hakios: sensors: libhakios.sensors in backboardd, vayu_sensors_real=1: accelerometer %d, "
	    "gyroscope %d, magnetometer %d, ambient light %d, proximity %d, proximity mask %#x\n", want_accel,
	    want_gyro, want_mag, want_als, want_prox, prox_near_mask);
	if (pthread_create(&thread, NULL, sensors_thread, NULL) != 0) {
		say("hakios: sensors: no thread to be had\n");
		return;
	}
	pthread_detach(thread);
}
