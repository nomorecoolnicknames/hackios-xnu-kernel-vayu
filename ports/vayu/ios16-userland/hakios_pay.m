/*
 * hakios_pay.m — Apple Pay / Mir Demo LARP presentation sheet (nfc_pay=1).
 *
 * Triggered by double-pressing the side button (com.hakios.button.lock.double from inject.c).
 * Uses real Touch ID via LocalAuthentication (LAContext -> vayu_biod -> Goodix TA), shows a
 * native-styled card sheet with real haptic feedback and animated checkmark, and on real
 * biometric verification fires com.hakios.nfc.arm to put the PN553 into real ISO 14443-4A
 * Listen Mode EMV L2 demo HCE (vayu_nfc_ctl --wait-notify).
 *
 * Honest scope: clearly marked "DEMO CARD" (no Apple SE / no NSPK issuer keys; GENERATE AC
 * honestly returns 6985). No status bar overlay.
 */
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#include <notify.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <dlfcn.h>
#include <sys/sysctl.h>
#include <string.h>
#include <time.h>

static UIWindow *gPayWindow;
static UILabel *gPayStatusLabel;
static CAShapeLayer *gPayCheckLayer;
static UIView *gPayCheckRing;
static BOOL gPayShowing;
static uint64_t gPaySessionId;

static void
pay_arm_radio(void)
{
	static int token = NOTIFY_TOKEN_INVALID;
	uint64_t cur = 0;

	if (token == NOTIFY_TOKEN_INVALID &&
	    notify_register_check("com.hakios.nfc.arm", &token) != NOTIFY_STATUS_OK) {
		token = NOTIFY_TOKEN_INVALID;
		return;
	}
	notify_get_state(token, &cur);
	notify_set_state(token, cur + 1);
	notify_post("com.hakios.nfc.arm");
	NSLog(@"hakios: pay: Touch ID verified -> armed PN553 Listen Mode (seq=%llu)",
	    (unsigned long long)(cur + 1));
}

static void
pay_dismiss(void)
{
	if (!gPayShowing) return;
	gPayShowing = NO;
	gPaySessionId++;
	UIWindow *w = gPayWindow;
	gPayWindow = nil;
	gPayStatusLabel = nil;
	gPayCheckLayer = nil;
	gPayCheckRing = nil;
	if (w != nil) {
		[UIView animateWithDuration:0.22 animations:^{
			w.alpha = 0.0;
		} completion:^(__unused BOOL finished) {
			w.hidden = YES;
			[w release];
		}];
	}
}

@interface HakiosPayTap : NSObject
- (void)onTap:(id)sender;
@end
@implementation HakiosPayTap
- (void)onTap:(__unused id)sender {
	pay_dismiss();
}
@end
static HakiosPayTap *gPayTap;

static UIWindowScene *
pay_foreground_scene(void)
{
	UIApplication *app = [UIApplication sharedApplication];
	if (app == nil) return nil;
	NSSet *scenes = [app connectedScenes];
	UIWindowScene *fallback = nil;
	for (id s in scenes) {
		if (![s isKindOfClass:[UIWindowScene class]]) continue;
		UIWindowScene *ws = (UIWindowScene *)s;
		if (ws.activationState == UISceneActivationStateForegroundActive) {
			return ws;
		}
		if (fallback == nil) fallback = ws;
	}
	return fallback;
}

static void
pay_show_verified(uint64_t sid)
{
	if (!gPayShowing || sid != gPaySessionId) return;
	if (gPayStatusLabel != nil) {
		gPayStatusLabel.text = @"Готово — поднесите к терминалу";
		gPayStatusLabel.textColor = [UIColor colorWithRed:0.35 green:0.95 blue:0.55 alpha:1.0];
	}
	if (gPayCheckRing != nil) {
		gPayCheckRing.layer.borderColor = [UIColor colorWithRed:0.25 green:0.88 blue:0.48 alpha:1.0].CGColor;
	}
	if (gPayCheckLayer != nil) {
		gPayCheckLayer.hidden = NO;
		CABasicAnimation *anim = [CABasicAnimation animationWithKeyPath:@"strokeEnd"];
		anim.fromValue = @(0.0);
		anim.toValue = @(1.0);
		anim.duration = 0.30;
		anim.timingFunction = [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseOut];
		gPayCheckLayer.strokeEnd = 1.0;
		[gPayCheckLayer addAnimation:anim forKey:@"drawCheck"];
	}
	UINotificationFeedbackGenerator *haptic = [[UINotificationFeedbackGenerator alloc] init];
	[haptic prepare];
	[haptic notificationOccurred:UINotificationFeedbackTypeSuccess];
	[haptic release];
	pay_arm_radio();
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(35 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
		if (gPayShowing && sid == gPaySessionId) {
			pay_dismiss();
		}
	});
}

static void
pay_show_sheet(void)
{
	if (gPayShowing) {
		pay_dismiss();
		return;
	}
	UIWindowScene *scene = pay_foreground_scene();
	CGRect bounds = scene ? scene.coordinateSpace.bounds : [UIScreen mainScreen].bounds;
	UIWindow *win = scene ? [[UIWindow alloc] initWithWindowScene:scene] : [[UIWindow alloc] initWithFrame:bounds];
	win.windowLevel = UIWindowLevelAlert + 50.0;
	win.backgroundColor = [UIColor colorWithWhite:0.0 alpha:0.68];
	win.alpha = 0.0;

	UIViewController *vc = [[UIViewController alloc] init];
	vc.view.backgroundColor = [UIColor clearColor];
	win.rootViewController = vc;

	if (gPayTap == nil) gPayTap = [[HakiosPayTap alloc] init];
	UITapGestureRecognizer *tap = [[UITapGestureRecognizer alloc] initWithTarget:gPayTap action:@selector(onTap:)];
	[vc.view addGestureRecognizer:tap];
	[tap release];

	CGFloat cw = MIN(bounds.size.width - 44.0, 340.0);
	CGFloat ch = cw * 0.62;
	UIView *card = [[UIView alloc] initWithFrame:CGRectMake((bounds.size.width - cw) * 0.5, 118.0, cw, ch)];
	card.layer.cornerRadius = 18.0;
	card.layer.masksToBounds = YES;
	card.layer.borderWidth = 1.0;
	card.layer.borderColor = [UIColor colorWithWhite:1.0 alpha:0.22].CGColor;

	CAGradientLayer *grad = [CAGradientLayer layer];
	grad.frame = card.bounds;
	grad.colors = @[
		(id)[UIColor colorWithRed:0.06 green:0.14 blue:0.24 alpha:1.0].CGColor,
		(id)[UIColor colorWithRed:0.09 green:0.32 blue:0.28 alpha:1.0].CGColor,
		(id)[UIColor colorWithRed:0.05 green:0.18 blue:0.26 alpha:1.0].CGColor
	];
	grad.startPoint = CGPointMake(0.0, 0.0);
	grad.endPoint = CGPointMake(1.0, 1.0);
	[card.layer insertSublayer:grad atIndex:0];

	UILabel *title = [[UILabel alloc] initWithFrame:CGRectMake(20, 18, cw - 40, 28)];
	title.text = @"MIR • HakiOS Pay";
	title.textColor = [UIColor whiteColor];
	title.font = [UIFont boldSystemFontOfSize:20.0];
	[card addSubview:title];
	[title release];

	UILabel *badge = [[UILabel alloc] initWithFrame:CGRectMake(cw - 110, 20, 90, 22)];
	badge.text = @"DEMO CARD";
	badge.textAlignment = NSTextAlignmentCenter;
	badge.textColor = [UIColor colorWithRed:0.75 green:1.0 blue:0.85 alpha:1.0];
	badge.font = [UIFont boldSystemFontOfSize:11.0];
	badge.layer.cornerRadius = 6.0;
	badge.layer.borderWidth = 1.0;
	badge.layer.borderColor = [UIColor colorWithRed:0.45 green:0.95 blue:0.65 alpha:0.6].CGColor;
	[card addSubview:badge];
	[badge release];

	UILabel *pan = [[UILabel alloc] initWithFrame:CGRectMake(20, ch - 68, cw - 40, 26)];
	pan.text = @"9999  ••••  ••••  0004";
	pan.textColor = [UIColor colorWithWhite:0.96 alpha:0.95];
	pan.font = [UIFont monospacedDigitSystemFontOfSize:18.0 weight:UIFontWeightMedium];
	[card addSubview:pan];
	[pan release];

	UILabel *sub = [[UILabel alloc] initWithFrame:CGRectMake(20, ch - 36, cw - 40, 20)];
	sub.text = @"HAKIOS/DEMO • EMV L2 + NDEF (PN553)";
	sub.textColor = [UIColor colorWithWhite:0.85 alpha:0.75];
	sub.font = [UIFont systemFontOfSize:12.0];
	[card addSubview:sub];
	[sub release];

	[vc.view addSubview:card];
	[card release];

	CGFloat ry = 118.0 + ch + 44.0;
	UIView *ring = [[UIView alloc] initWithFrame:CGRectMake((bounds.size.width - 68.0) * 0.5, ry, 68.0, 68.0)];
	ring.layer.cornerRadius = 34.0;
	ring.layer.borderWidth = 3.0;
	ring.layer.borderColor = [UIColor colorWithRed:0.25 green:0.62 blue:1.0 alpha:0.9].CGColor;
	[vc.view addSubview:ring];

	CAShapeLayer *check = [CAShapeLayer layer];
	UIBezierPath *path = [UIBezierPath bezierPath];
	[path moveToPoint:CGPointMake(18.0, 35.0)];
	[path addLineToPoint:CGPointMake(30.0, 47.0)];
	[path addLineToPoint:CGPointMake(51.0, 22.0)];
	check.path = path.CGPath;
	check.strokeColor = [UIColor colorWithRed:0.25 green:0.92 blue:0.50 alpha:1.0].CGColor;
	check.fillColor = [UIColor clearColor].CGColor;
	check.lineWidth = 4.0;
	check.lineCap = kCALineCapRound;
	check.lineJoin = kCALineJoinRound;
	check.strokeEnd = 0.0;
	check.hidden = YES;
	[ring.layer addSublayer:check];

	UILabel *status = [[UILabel alloc] initWithFrame:CGRectMake(24.0, ry + 84.0, bounds.size.width - 48.0, 46.0)];
	status.text = @"Подтвердите через Touch ID";
	status.textAlignment = NSTextAlignmentCenter;
	status.numberOfLines = 2;
	status.textColor = [UIColor whiteColor];
	status.font = [UIFont systemFontOfSize:17.0 weight:UIFontWeightSemibold];
	[vc.view addSubview:status];

	UILabel *hint = [[UILabel alloc] initWithFrame:CGRectMake(24.0, bounds.size.height - 68.0, bounds.size.width - 48.0, 24.0)];
	hint.text = @"Нажмите в любом месте для закрытия";
	hint.textAlignment = NSTextAlignmentCenter;
	hint.textColor = [UIColor colorWithWhite:1.0 alpha:0.55];
	hint.font = [UIFont systemFontOfSize:13.0];
	[vc.view addSubview:hint];
	[hint release];

	gPayWindow = win;
	gPayCheckRing = ring;
	gPayCheckLayer = check;
	gPayStatusLabel = status;
	gPayShowing = YES;
	uint64_t sid = ++gPaySessionId;
	[ring release];
	[status release];
	[vc release];

	[win makeKeyAndVisible];
	[UIView animateWithDuration:0.22 animations:^{
		win.alpha = 1.0;
	}];

	dlopen("/System/Library/Frameworks/LocalAuthentication.framework/LocalAuthentication", RTLD_NOW);
	Class laCls = objc_getClass("LAContext");
	id ctx = laCls ? ((id (*)(Class, SEL))objc_msgSend)(laCls, sel_registerName("new")) : nil;
	SEL evalSel = sel_registerName("evaluatePolicy:localizedReason:reply:");
	if (ctx == nil || !class_getInstanceMethod(object_getClass(ctx), evalSel)) {
		NSLog(@"hakios: pay: LAContext unavailable; staying locked (no bypass)");
		if (gPayStatusLabel != nil) {
			gPayStatusLabel.text = @"Touch ID недоступен";
		}
		if (ctx != nil) [ctx release];
		return;
	}
	((void (*)(id, SEL, long, id, id))objc_msgSend)(ctx, evalSel, 1L,
	    @"Подтвердите демо-карту HakiOS NFC", ^(BOOL success, NSError *error) {
		dispatch_async(dispatch_get_main_queue(), ^{
			if (success) {
				pay_show_verified(sid);
			} else if (gPayShowing && sid == gPaySessionId) {
				NSLog(@"hakios: pay: Touch ID declined: %@", error);
				if (gPayStatusLabel != nil) {
					gPayStatusLabel.text = @"Touch ID не подтверждён — попробуйте снова";
					gPayStatusLabel.textColor = [UIColor colorWithRed:1.0 green:0.45 blue:0.45 alpha:1.0];
				}
			}
		});
	});
	[ctx release];
}

static void
pay_trigger(void)
{
	static uint64_t last_ns;
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
		uint64_t now_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
		if (last_ns != 0 && now_ns - last_ns < 400000000ULL) return;
		last_ns = now_ns;
	}
	pay_show_sheet();
}

static int
pay_bootarg_on(const char *name)
{
	char buf[4096];
	size_t len = sizeof(buf), nlen = strlen(name);
	if (sysctlbyname("kern.bootargs", buf, &len, NULL, 0) != 0 || len == 0) return 0;
	if (len >= sizeof(buf)) len = sizeof(buf) - 1;
	buf[len] = 0;
	char *p = buf;
	while (*p) {
		while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
		if (!*p) break;
		char *e = p;
		while (*e && *e != ' ' && *e != '\t' && *e != '\n' && *e != '\r') e++;
		if ((size_t)(e - p) > nlen && strncmp(p, name, nlen) == 0 && p[nlen] == '=') {
			char *stop = NULL;
			unsigned long v = strtoul(p + nlen + 1, &stop, 0);
			if (stop != p + nlen + 1 && v != 0) return 1;
		}
		p = e;
	}
	return 0;
}

static IMP gOrigLockDoublePress;
static BOOL gPaySwizzled;

static void
hakios_lock_double_press(id self, SEL _cmd, id arg)
{
	if (gOrigLockDoublePress != NULL) {
		((void (*)(id, SEL, id))gOrigLockDoublePress)(self, _cmd, arg);
	}
	NSLog(@"hakios: pay: -[SBLockHardwareButton doublePress:] -> VayuPay sheet");
	dispatch_async(dispatch_get_main_queue(), ^{ pay_trigger(); });
}

void
hakios_pay_install(void)
{
	static int token = NOTIFY_TOKEN_INVALID;
	notify_register_dispatch("com.hakios.button.lock.double", &token,
	    dispatch_get_main_queue(), ^(__unused int t) {
		pay_trigger();
	});
	if (!gPaySwizzled && pay_bootarg_on("vayu_pay_dblclick")) {
		Class cls = objc_getClass("SBLockHardwareButton");
		Method m = cls ? class_getInstanceMethod(cls, sel_registerName("doublePress:")) : NULL;
		if (m != NULL) {
			gOrigLockDoublePress = method_getImplementation(m);
			if (gOrigLockDoublePress != (IMP)hakios_lock_double_press) {
				method_setImplementation(m, (IMP)hakios_lock_double_press);
				gPaySwizzled = YES;
				NSLog(@"hakios: pay: swizzled -[SBLockHardwareButton doublePress:] (vayu_pay_dblclick=1)");
			}
		}
	}
	NSLog(@"hakios: pay: side-button double-press sheet installed");
}
