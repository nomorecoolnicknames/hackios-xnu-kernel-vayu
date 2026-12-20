/*
 * app_register: ask LaunchServices to take an application bundle that lives outside the
 * system image's /Applications (a read-only volume here) and to publish it to SpringBoard.
 *
 * why: the port mounts the "system" image at / (with /Applications, 168 apps, EROFS) and the
 * root image's files under /redwood. Everything the root image adds lands in
 * /redwood/Applications, which no LaunchServices scan ever looks at, so the app count stays
 * 168 and VayuNFC / NFC Tools have no record and no icon. ls_rebuild --app=<arg> is
 * applicationProxyForIdentifier: (an identifier, not a path) and answers "registered,
 * bundle (no bundle URL)" for the path string - it never registered anything.
 *
 * usage: app_register [--check] BUNDLE_PATH...
 *   --check: only print what LaunchServices holds now.
 *
 * The private call is -[LSApplicationWorkspace registerApplication:] (present in the 16.5
 * CoreServices: the selector name is in __objc_methname at 0x181d97084, next to
 * installApplication:withOptions:error: 0x181d93175 and unregisterApplication: 0x181d9ad51).
 * If a build of the framework does not answer it, installApplication:withOptions:error: is
 * tried next, and the tool says exactly which selector it used, so the log decides.
 *
 * --install: the local path for an application this project builds itself, in place of the one iOS
 * uses. installd hands an installation to installcoordinationd, which wants a bundle Apple has
 * signed and a writable /private/var/containers; this port has neither, so --install takes an
 * already-built application bundle (an .ipa is a zip, and the machine that builds one unpacks it;
 * the bundle is what is installed here), copies it to /private/var/mobile/Applications/<identifier>
 * owned by mobile, and registers it with LaunchServices -- the same two steps that put VayuNFC and
 * NFC Tools on the home screen. It runs only with vayu_app_compat=1 in the boot-args, the argument
 * that also makes the kernel answer the container question for a program of mobile's (bsd/kern/
 * kern_minimac.c), and only as root, since it writes where mobile may not.
 *
 * Its signature is read and never trusted: a bundle with no code signature at all (ours) and a
 * bundle signed ad hoc are both installed, and one carrying a signature of another kind is
 * refused with the flags it carries printed, because this kernel has no trust anchor and will not
 * pretend to be one.
 *
 * --fairplay: what the FairPlay daemon of this image will find, printed and nothing changed. The chain an
 * activation or an App Store sign-in hangs on is four things on disk and two switches: /usr/sbin/fairplayd.H2
 * (the daemon -- unbundled, so CoreFoundation's own Info.plist lookup fails for it by design, and that is not a
 * fault of this image), the library this project injects into it (the job plist's DYLD_INSERT_LIBRARIES), the
 * two switches that library reads (vayu_fairplay_trace, vayu_fairplay_env, which reach it through the
 * environment or the boot-args) and the signature of both. The run that follows is the measurement; this only
 * says whether the measurement is possible, so that a boot is not spent on a library that was never loaded.
 */
#import <Foundation/Foundation.h>
#include <objc/message.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define MOBILE_ID 501
#define COMPAT_INSTALL_ROOT     "/private/var/mobile/Applications"

/*
 * A boot-argument that is ours and set to a plain 1 -- read the way the rest of this userland reads them, and
 * a plain 1 only, so that vayu_app_compat=10 is not one. One reader for all of them: the kernel's switches and
 * the two the FairPlay library reads are the same kind of thing.
 */
static BOOL
boot_arg_is_one(const char *name)
{
	char arguments[1024];
	size_t size = sizeof(arguments), length = strlen(name);
	const char *found;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0) {
		return NO;
	}
	arguments[sizeof(arguments) - 1] = '\0';
	found = arguments;
	while ((found = strstr(found, name)) != NULL) {
		if ((found == arguments || found[-1] == ' ') && found[length] == '=' && found[length + 1] == '1' &&
		    (found[length + 2] == '\0' || found[length + 2] == ' ')) {
			return YES;
		}
		found += length;
	}
	return NO;
}

static BOOL
app_compat(void)
{
	return boot_arg_is_one("vayu_app_compat");
}

static void
load_launchservices(void)
{
	static const char *const paths[] = {
		"/System/Library/Frameworks/MobileCoreServices.framework/MobileCoreServices",
		"/System/Library/Frameworks/CoreServices.framework/CoreServices",
	};
	unsigned i;

	if (NSClassFromString(@"LSApplicationWorkspace") != Nil) {
		return;
	}
	for (i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		if (dlopen(paths[i], RTLD_NOW | RTLD_GLOBAL) != NULL) {
			fprintf(stderr, "app_register: loaded %s\n", paths[i]);
		}
	}
}

static id
proxy_for(NSString *identifier)
{
	Class app_class = NSClassFromString(@"LSApplicationProxy");

	if (app_class == Nil || ![app_class respondsToSelector:@selector(applicationProxyForIdentifier:)]) {
		return nil;
	}
	return ((id (*)(id, SEL, id))objc_msgSend)(app_class,
	    @selector(applicationProxyForIdentifier:), identifier);
}

static NSString *
proxy_path(id proxy)
{
	NSURL *url;

	if (proxy == nil || ![proxy respondsToSelector:@selector(bundleURL)]) {
		return nil;
	}
	url = ((id (*)(id, SEL))objc_msgSend)(proxy, @selector(bundleURL));
	if (![url isKindOfClass:[NSURL class]]) {
		return nil;
	}
	return [url path];
}

static NSString *
bundle_identifier(NSString *path)
{
	NSDictionary *plist = [NSDictionary dictionaryWithContentsOfFile:
	    [path stringByAppendingPathComponent:@"Info.plist"]];
	id value = [plist objectForKey:@"CFBundleIdentifier"];

	return [value isKindOfClass:[NSString class]] ? value : nil;
}

/*
 * What the code signature of a bundle says, read from the Mach-O of its executable: LC_CODE_SIGNATURE,
 * then the embedded SuperBlob, then the flags of its CodeDirectory (osfmk/kern/cs_blobs.h:
 * CSMAGIC_EMBEDDED_SIGNATURE 0xfade0cc0, CSMAGIC_CODEDIRECTORY 0xfade0c02, CS_ADHOC 0x2 -- and every
 * one of those signature blobs is big-endian, while the load commands of the Mach-O are not).
 */
#define SIGNATURE_ABSENT        0
#define SIGNATURE_ADHOC         1
#define SIGNATURE_OTHER         2
#define CS_ADHOC_BIT            0x00000002
#define CSMAGIC_SUPERBLOB       0xfade0cc0
#define CSMAGIC_CODEDIRECTORY   0xfade0c02
#define MACH_MAGIC_64_BYTES     0xfeedfacf
#define FAT_MAGIC_BYTES         0xcafebabe
#define LC_CODE_SIGNATURE_BYTES 0x1d
#define CPU_TYPE_ARM64_BYTES    0x0100000c
#define SIGNATURE_MAX_BYTES     (4u << 20)

static uint32_t
be32(const uint8_t *bytes)
{
	return ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16) | ((uint32_t)bytes[2] << 8) | (uint32_t)bytes[3];
}

static uint32_t
le32(const uint8_t *bytes)
{
	return ((uint32_t)bytes[3] << 24) | ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[1] << 8) | (uint32_t)bytes[0];
}

/* Where the arm64 half of a Mach-O starts: 0 for a thin file, and the offset of its slice in a fat one. */
static off_t
arm64_slice(int fd, const uint8_t *head)
{
	uint32_t arches, i;

	if (be32(head) != FAT_MAGIC_BYTES) {
		return 0;
	}
	arches = be32(head + 4);
	if (arches == 0 || arches > 32) {
		return -1;
	}
	for (i = 0; i < arches; i++) {
		uint8_t arch[20];

		if (pread(fd, arch, sizeof(arch), 8 + (off_t)i * 20) != (ssize_t)sizeof(arch)) {
			return -1;
		}
		if (be32(arch) == CPU_TYPE_ARM64_BYTES) {
			return (off_t)be32(arch + 8);
		}
	}
	return -1;
}

static int
signature_kind(const char *path, uint32_t *flags_out, char *detail, size_t detail_size)
{
	uint8_t head[32];
	uint8_t *commands = NULL;
	uint8_t *blob = NULL;
	uint32_t sizeofcmds, dataoff = 0, datasize = 0, i, count;
	off_t slice, at;
	int fd, kind = SIGNATURE_ABSENT;

	*flags_out = 0;
	detail[0] = '\0';
	fd = open(path, O_RDONLY);
	if (fd < 0) {
		snprintf(detail, detail_size, "the executable cannot be read: %s", strerror(errno));
		return SIGNATURE_OTHER;
	}
	if (pread(fd, head, sizeof(head), 0) != (ssize_t)sizeof(head)) {
		snprintf(detail, detail_size, "no Mach-O header");
		close(fd);
		return SIGNATURE_OTHER;
	}
	slice = arm64_slice(fd, head);
	if (slice < 0) {
		snprintf(detail, detail_size, "no arm64 slice");
		close(fd);
		return SIGNATURE_OTHER;
	}
	if (pread(fd, head, sizeof(head), slice) != (ssize_t)sizeof(head) || le32(head) != MACH_MAGIC_64_BYTES) {
		snprintf(detail, detail_size, "no 64-bit arm64 Mach-O header");
		close(fd);
		return SIGNATURE_OTHER;
	}
	sizeofcmds = le32(head + 20);
	if (sizeofcmds < 8 || sizeofcmds > (1u << 20)) {
		snprintf(detail, detail_size, "load commands of %u bytes are out of range", sizeofcmds);
		close(fd);
		return SIGNATURE_OTHER;
	}
	commands = malloc(sizeofcmds);
	if (commands == NULL) {
		snprintf(detail, detail_size, "no memory for the load commands");
		close(fd);
		return SIGNATURE_OTHER;
	}
	if (pread(fd, commands, sizeofcmds, slice + (off_t)sizeof(head)) != (ssize_t)sizeofcmds) {
		snprintf(detail, detail_size, "the load commands are past the end of the file");
		free(commands);
		close(fd);
		return SIGNATURE_OTHER;
	}
	for (at = 0; at + 8 <= (off_t)sizeofcmds; at += (off_t)le32(commands + at + 4)) {
		uint32_t cmd = le32(commands + at);
		uint32_t cmdsize = le32(commands + at + 4);

		if (cmdsize < 8 || at + (off_t)cmdsize > (off_t)sizeofcmds) {
			break;
		}
		if (cmd == LC_CODE_SIGNATURE_BYTES && cmdsize >= 16) {
			dataoff = le32(commands + at + 8);
			datasize = le32(commands + at + 12);
		}
	}
	free(commands);
	if (dataoff == 0 || datasize == 0) {
		close(fd);
		return SIGNATURE_ABSENT;                /* nothing was ever attached to this executable */
	}
	if (datasize > SIGNATURE_MAX_BYTES) {
		snprintf(detail, detail_size, "a signature of %u bytes is not one", datasize);
		close(fd);
		return SIGNATURE_OTHER;
	}
	blob = malloc(datasize);
	if (blob == NULL) {
		snprintf(detail, detail_size, "no memory for the signature");
		close(fd);
		return SIGNATURE_OTHER;
	}
	if (pread(fd, blob, datasize, slice + (off_t)dataoff) != (ssize_t)datasize) {
		snprintf(detail, detail_size, "the signature is past the end of the file");
		free(blob);
		close(fd);
		return SIGNATURE_OTHER;
	}
	close(fd);
	if (datasize < 12 || be32(blob) != CSMAGIC_SUPERBLOB) {
		snprintf(detail, detail_size, "the signature is not an embedded SuperBlob (magic %#x)",
		    datasize >= 4 ? be32(blob) : 0);
		free(blob);
		return SIGNATURE_OTHER;
	}
	count = be32(blob + 8);
	for (i = 0; i < count && 12 + (i + 1) * 8 <= datasize; i++) {
		uint32_t type = be32(blob + 12 + i * 8);
		uint32_t offset = be32(blob + 16 + i * 8);

		if (type != 0 || offset < 12 || offset + 16 > datasize ||
		    be32(blob + offset) != CSMAGIC_CODEDIRECTORY) {
			continue;
		}
		*flags_out = be32(blob + offset + 12);
		kind = (*flags_out & CS_ADHOC_BIT) != 0 ? SIGNATURE_ADHOC : SIGNATURE_OTHER;
		snprintf(detail, detail_size, "code signature flags %#x", *flags_out);
		break;
	}
	free(blob);
	if (kind == SIGNATURE_ABSENT) {
		snprintf(detail, detail_size, "a signature without a CodeDirectory");
		kind = SIGNATURE_OTHER;
	}
	return kind;
}

/*
 * Copy one bundle tree with the ownership and the modes an installed application has: mobile's,
 * directories and executables runnable. What installd would have made of it, without the parts of
 * an installation this port has not got (a container, a signature Apple would accept, a writable
 * /private/var/containers).
 */
static int
copy_owned(NSString *from, NSString *to)
{
	NSFileManager *files = [NSFileManager defaultManager];
	NSDirectoryEnumerator *walk;
	NSError *error = nil;
	NSString *item;

	if (![files copyItemAtPath:from toPath:to error:&error]) {
		fprintf(stderr, "app_register: copying %s to %s failed: %s\n", [from UTF8String],
		    [to UTF8String], error != nil ? [[error description] UTF8String] : "no error given");
		return -1;
	}
	walk = [files enumeratorAtPath:to];
	while ((item = [walk nextObject]) != nil) {
		NSString *path = [to stringByAppendingPathComponent:item];
		const char *name = [path fileSystemRepresentation];
		struct stat st;

		if (name == NULL || lstat(name, &st) != 0) {
			continue;
		}
		(void)lchown(name, MOBILE_ID, MOBILE_ID);
		if (S_ISDIR(st.st_mode)) {
			(void)chmod(name, 0755);
		} else if (S_ISREG(st.st_mode) && (st.st_mode & 0111) != 0) {
			(void)chmod(name, 0755);
		}
	}
	(void)lchown([to fileSystemRepresentation], MOBILE_ID, MOBILE_ID);
	(void)chmod([to fileSystemRepresentation], 0755);
	return 0;
}

/* Install one bundle and answer where it went, or nil with the reason said. */
static NSString *
install_bundle(NSString *from, BOOL replace)
{
	NSFileManager *files = [NSFileManager defaultManager];
	NSString *identifier = bundle_identifier(from);
	NSDictionary *plist;
	NSString *to, *value;
	uint32_t flags = 0;
	char detail[160] = "";
	int kind;

	if (identifier == nil) {
		fprintf(stderr, "app_register: %s: no Info.plist/CFBundleIdentifier\n", [from UTF8String]);
		return nil;
	}
	if ([identifier length] == 0 || [identifier rangeOfString:@"/"].location != NSNotFound ||
	    [identifier rangeOfString:@".."].location != NSNotFound) {
		fprintf(stderr, "app_register: %s: refusing an identifier that is not one: %s\n",
		    [from UTF8String], [identifier UTF8String]);
		return nil;
	}
	plist = [NSDictionary dictionaryWithContentsOfFile:[from stringByAppendingPathComponent:@"Info.plist"]];
	value = [plist objectForKey:@"CFBundleExecutable"];
	if (![value isKindOfClass:[NSString class]]) {
		fprintf(stderr, "app_register: %s: no CFBundleExecutable\n", [from UTF8String]);
		return nil;
	}
	kind = signature_kind([[from stringByAppendingPathComponent:value] fileSystemRepresentation],
	    &flags, detail, sizeof(detail));
	if (kind == SIGNATURE_OTHER) {
		fprintf(stderr, "app_register: %s: not installed here: %s; this stand installs an unsigned "
		    "or an ad-hoc signed bundle, and has no trust anchor for another kind\n",
		    [from UTF8String], detail[0] != '\0' ? detail : "unknown signature");
		return nil;
	}
	fprintf(stderr, "app_register: %s: %s%s%s\n", [from UTF8String],
	    kind == SIGNATURE_ADHOC ? "ad hoc signed" : "no code signature (built here)",
	    detail[0] != '\0' ? ", " : "", detail);

	to = [NSString stringWithFormat:@"%s/%@", COMPAT_INSTALL_ROOT, identifier];
	if ([files fileExistsAtPath:to]) {
		NSError *error = nil;

		if (!replace) {
			fprintf(stderr, "app_register: %s: already installed at %s (--replace overwrites it)\n",
			    [from UTF8String], [to UTF8String]);
			return nil;
		}
		if (![files removeItemAtPath:to error:&error]) {
			fprintf(stderr, "app_register: %s: cannot replace %s: %s\n", [from UTF8String],
			    [to UTF8String], error != nil ? [[error description] UTF8String] : "no error given");
			return nil;
		}
	}
	{
		NSError *error = nil;

		if (![files createDirectoryAtPath:@COMPAT_INSTALL_ROOT withIntermediateDirectories:YES
		    attributes:nil error:&error]) {
			fprintf(stderr, "app_register: cannot make %s: %s\n", COMPAT_INSTALL_ROOT,
			    error != nil ? [[error description] UTF8String] : "no error given");
			return nil;
		}
	}
	if (copy_owned(from, to) != 0) {
		return nil;
	}
	fprintf(stderr, "app_register: %s: installed at %s, owner %d\n", [identifier UTF8String],
	    [to UTF8String], MOBILE_ID);
	return to;
}

static void
say_state(NSString *path, NSString *identifier)
{
	id proxy = proxy_for(identifier);
	NSString *held = proxy_path(proxy);

	fprintf(stderr, "app_register: %s: %s record %s, bundle %s%s%s\n",
	    [identifier UTF8String],
	    [path UTF8String],
	    proxy != nil ? "present" : "ABSENT",
	    held != nil ? [held UTF8String] : "(no bundle URL)",
	    held != nil && [held isEqualToString:path] ? " (this bundle)" : "",
	    proxy != nil && held == nil ? "  <- the 'registered, bundle (no bundle URL)' trap" : "");
}

/* ---- --fairplay: whether this run's measurement is possible at all ------------------------------- */

#define FAIRPLAY_DAEMON         "/usr/sbin/fairplayd.H2"
#define FAIRPLAY_LIBRARY        "/redwood/lib/libhakios.fairplay.dylib"
#define FAIRPLAY_JOB            "/System/Library/LaunchDaemons/com.apple.fairplayd.H2.plist"

/* One path, what is there and what its signature says: the two questions that decide whether it can be run. */
static void
say_fairplay_path(const char *path)
{
	uint32_t flags = 0;
	char detail[160] = "";
	struct stat st;
	int kind;

	if (stat(path, &st) != 0) {
		fprintf(stderr, "app_register: %s: NOT THERE (%s)\n", path, strerror(errno));
		return;
	}
	kind = signature_kind(path, &flags, detail, sizeof(detail));
	fprintf(stderr, "app_register: %s: %lld byte(s), %s%s%s\n", path, (long long)st.st_size,
	    kind == SIGNATURE_ADHOC ? "ad hoc signed" : kind == SIGNATURE_ABSENT ? "no code signature" :
	    "a signature of another kind", detail[0] != '\0' ? ", " : "", detail);
}

/*
 * The switches as the daemon will see them: its environment first (the job plist's EnvironmentVariables is the
 * copy that reaches a process of mobile's, which may be refused the boot-args), this shell's second (a
 * launchctl setenv would be), the boot-args last.
 */
static void
say_fairplay_switch(NSDictionary *environment, const char *name)
{
	id value = environment != nil ? [environment objectForKey:[NSString stringWithUTF8String:name]] : nil;
	const char *here = getenv(name);

	fprintf(stderr, "app_register: %s: job plist %s, this shell %s, boot-args %s\n", name,
	    [value isKindOfClass:[NSString class]] ? [(NSString *)value UTF8String] : "(not set)",
	    here != NULL ? here : "(not set)", boot_arg_is_one(name) ? "=1" : "(not 1)");
}

static void
fairplay_report(void)
{
	NSDictionary *job;
	NSDictionary *environment = nil;
	id value;
	unsigned services = 0;

	fprintf(stderr, "app_register: --fairplay: what this image's FairPlay daemon will find; nothing is changed "
	    "here, and the run that follows is the measurement\n");
	say_fairplay_path(FAIRPLAY_DAEMON);
	say_fairplay_path(FAIRPLAY_LIBRARY);
	job = [NSDictionary dictionaryWithContentsOfFile:@FAIRPLAY_JOB];
	if (job == nil) {
		fprintf(stderr, "app_register: %s: cannot be read, so what launchd starts is unknown here (%s)\n",
		    FAIRPLAY_JOB, strerror(errno));
	} else {
		value = [job objectForKey:@"MachServices"];
		services = [value isKindOfClass:[NSDictionary class]] ? (unsigned)[(NSDictionary *)value count] : 0;
		value = [job objectForKey:@"EnvironmentVariables"];
		if ([value isKindOfClass:[NSDictionary class]]) {
			environment = value;
		}
		fprintf(stderr, "app_register: %s: %u Mach service(s), RunAtLoad %s, KeepAlive %s\n", FAIRPLAY_JOB,
		    services, [job objectForKey:@"RunAtLoad"] != nil ? "set" : "not set",
		    [job objectForKey:@"KeepAlive"] != nil ? "set" : "NOT set");
		value = environment != nil ? [environment objectForKey:@"DYLD_INSERT_LIBRARIES"] : nil;
		fprintf(stderr, "app_register: DYLD_INSERT_LIBRARIES: %s%s\n",
		    [value isKindOfClass:[NSString class]] ? [(NSString *)value UTF8String] : "(not in the job's "
		    "environment)",
		    [value isKindOfClass:[NSString class]] &&
		    [(NSString *)value rangeOfString:@FAIRPLAY_LIBRARY].location != NSNotFound ?
		    " -- the library is injected" : " -- the library is NOT injected, and nothing of this "
		    "project's runs inside the daemon");
	}
	say_fairplay_switch(environment, "vayu_fairplay_trace");
	say_fairplay_switch(environment, "vayu_fairplay_env");
	fprintf(stderr, "app_register: --fairplay: done; the daemon itself is started by launchd (launchctl start "
	    "com.apple.fairplayd.H2), and its console lines carry the prefix \"hakios: fairplayd:\"\n");
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		BOOL check = NO, install = NO, replace = NO, fairplay = NO;
		NSMutableArray *paths = [NSMutableArray array];
		int index = 1, failures = 0;
		Class workspace_class;
		id workspace;

		while (index < argc) {
			if (strcmp(argv[index], "--check") == 0) {
				check = YES;
			} else if (strcmp(argv[index], "--install") == 0) {
				install = YES;
			} else if (strcmp(argv[index], "--replace") == 0) {
				replace = YES;
			} else if (strcmp(argv[index], "--fairplay") == 0) {
				fairplay = YES;
			} else {
				break;
			}
			index++;
		}
		/*
		 * The FairPlay report stands alone: it needs no bundle, and it comes before every check that would
		 * refuse a run for the image's sake.
		 */
		if (fairplay) {
			fairplay_report();
			return 0;
		}
		if (index >= argc) {
			fprintf(stderr, "usage: app_register [--check] BUNDLE_PATH...\n"
			    "       app_register --install [--replace] BUNDLE_PATH...  (needs vayu_app_compat=1)\n"
			    "       app_register --fairplay  (what the FairPlay daemon will find; changes nothing)\n");
			return 2;
		}
		for (; index < argc; index++) {
			[paths addObject:[NSString stringWithUTF8String:argv[index]]];
		}
		/*
		 * The installation runs before the privileges are dropped, because it writes under
		 * /private/var/mobile/Applications and gives what it wrote to mobile; the registration
		 * that follows is mobile's own work, as it always was.
		 */
		if (install) {
			NSMutableArray *where = [NSMutableArray array];

			if (!app_compat()) {
				fprintf(stderr, "app_register: --install needs vayu_app_compat=1 in the boot-args\n");
				return 2;
			}
			if (getuid() != 0) {
				fprintf(stderr, "app_register: --install writes %s and gives it to mobile: "
				    "it runs as root\n", COMPAT_INSTALL_ROOT);
				return 2;
			}
			for (NSString *bundle in paths) {
				NSString *installed = install_bundle(bundle, replace);

				if (installed == nil) {
					failures++;
					continue;
				}
				[where addObject:installed];
			}
			fprintf(stderr, "app_register: --install: %d installed, %d refused\n",
			    (int)[where count], failures);
			[paths setArray:where];
		}
		/* the database SpringBoard reads is mobile's */
		if (getuid() == 0) {
			(void)setgroups(0, NULL);
			if (setgid(MOBILE_ID) != 0 || setuid(MOBILE_ID) != 0) {
				fprintf(stderr, "app_register: setgid/setuid: %s\n", strerror(errno));
				return 1;
			}
			setenv("HOME", "/var/mobile", 1);
			setenv("CFFIXED_USER_HOME", "/var/mobile", 1);
		}
		load_launchservices();
		workspace_class = NSClassFromString(@"LSApplicationWorkspace");
		workspace = [workspace_class performSelector:@selector(defaultWorkspace)];
		fprintf(stderr, "app_register: LSApplicationWorkspace %s, workspace %s\n",
		    workspace_class != Nil ? "found" : "MISSING", workspace != nil ? "made" : "nil");
		if (workspace == nil) {
			return 1;
		}
		/* what this process can actually send, said once: the log then explains the result */
		fprintf(stderr, "app_register: workspace answers: registerApplication: %d, "
		    "installApplication:withOptions:error: %d, unregisterApplication: %d, "
		    "registerPlugin: %d\n",
		    (int)[workspace respondsToSelector:@selector(registerApplication:)],
		    (int)[workspace respondsToSelector:@selector(installApplication:withOptions:error:)],
		    (int)[workspace respondsToSelector:@selector(unregisterApplication:)],
		    (int)[workspace respondsToSelector:@selector(registerPlugin:)]);

		for (NSString *path in paths) {
			NSString *identifier = bundle_identifier(path);
			NSDictionary *plist;

			if (identifier == nil) {
				fprintf(stderr, "app_register: %s: no Info.plist/CFBundleIdentifier\n",
				    [path UTF8String]);
				failures++;
				continue;
			}
			fprintf(stderr, "app_register: --- %s (%s) ---\n",
			    [path UTF8String], [identifier UTF8String]);
			say_state(path, identifier);
			if (check) {
				continue;
			}
			plist = [NSDictionary dictionaryWithContentsOfFile:
			    [path stringByAppendingPathComponent:@"Info.plist"]];
			fprintf(stderr, "app_register:   CFBundleExecutable = %s, CFBundleVersion = %s\n",
			    [[plist objectForKey:@"CFBundleExecutable"] isKindOfClass:[NSString class]] ?
			    [[plist objectForKey:@"CFBundleExecutable"] UTF8String] : "(none)",
			    [[plist objectForKey:@"CFBundleVersion"] isKindOfClass:[NSString class]] ?
			    [[plist objectForKey:@"CFBundleVersion"] UTF8String] : "(none)");
			if (proxy_path(proxy_for(identifier)) != nil) {
				fprintf(stderr, "app_register:   already has a bundle URL; nothing to register\n");
				continue;
			}
			if ([workspace respondsToSelector:@selector(registerApplication:)]) {
				NSURL *url = [NSURL fileURLWithPath:path];
				BOOL ok = ((BOOL (*)(id, SEL, id))objc_msgSend)(workspace,
				    @selector(registerApplication:), url);

				fprintf(stderr, "app_register:   -[LSApplicationWorkspace registerApplication:%s] -> %d\n",
				    [path UTF8String], (int)ok);
			} else if ([workspace respondsToSelector:@selector(installApplication:withOptions:error:)]) {
				NSURL *url = [NSURL fileURLWithPath:path];
				NSError *error = nil;
				BOOL ok = ((BOOL (*)(id, SEL, id, id, NSError **))objc_msgSend)(workspace,
				    @selector(installApplication:withOptions:error:), url, nil, &error);

				fprintf(stderr, "app_register:   -[LSApplicationWorkspace "
				    "installApplication:withOptions:error:%s] -> %d%s%s\n", [path UTF8String], (int)ok,
				    error != nil ? ", error " : "",
				    error != nil ? [[error description] UTF8String] : "");
			} else {
				fprintf(stderr, "app_register:   no registration selector answers; "
				    "the bundle stays unknown to LaunchServices\n");
			}
			/*
			 * lsd is a separate process: the record may show up in this process's view of
			 * the database a moment later. Poll for it instead of calling a successful
			 * registration a failure.
			 */
			{
				unsigned tries;

				for (tries = 0; tries < 30; tries++) {
					if (proxy_path(proxy_for(identifier)) != nil) {
						break;
					}
					[NSThread sleepForTimeInterval:0.1];
				}
				if (tries != 0) {
					fprintf(stderr, "app_register:   the record appeared after %u.%u s\n",
					    tries / 10, tries % 10);
				}
			}
			say_state(path, identifier);
			if (proxy_path(proxy_for(identifier)) == nil) {
				fprintf(stderr, "app_register:   still no bundle URL here; the authoritative "
				    "check is the next /redwood/bin/ls_rebuild --app=<bundle id>\n");
				failures++;
			}
		}
		if (!check) {
			Class app_class = NSClassFromString(@"LSApplicationProxy");
			(void)app_class;
			fprintf(stderr, "app_register: done, %d bundle(s) still without a bundle URL\n", failures);
		}
		return failures == 0 ? 0 : 1;
	}
}
