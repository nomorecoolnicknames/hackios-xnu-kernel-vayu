/*
 * Process 1 of the Darwin bring-up, until it hands over to the real launchd.
 *
 * It lives in the small image mounted on /redwood (see stage0.c) and
 *   - mounts a memory filesystem on /private/var and creates the directories
 *     a system expects there;
 *   - checks what the kernel can do for user space, one line per check;
 *   - runs the commands listed in etc/rc of its image: usually just
 *     "exec /sbin/launchd.ios", which turns process 1 into the iOS launchd;
 *   - halts the machine if it is still process 1 after that.
 *
 * Started with a file name by anything else, it is a command runner: that is
 * how a launchd job (LaunchDaemons/com.hakios.demo.plist) runs a list of
 * commands.
 *
 * Parts of it from other HakiOS ports (MIT, as this file): /private/var on HFS Plus (var_hfs=,
 * var_import=, src/var_hfs.h) after telegdyd/ios-vayu, branch vayu-dev, commit 274f9827f52f; the Metal plug-in's bind
 * (bind_metal_plugin) after telegdyd/ios-vayu, branch vayu-dev, commit 061e5a82d023; wire_limit= after
 * adelholzener69/hakios-xnu-kernel-raphael, branch raphael, commit 3233e8371422.
 */
#include "mini.h"
#include "vayu_wow_gestalt.h"
#include "vayu_i16_replay_cam_logic.h"
#include "vayu_store_f38_logic.h" /* n03_f38_init_hdr */

#define PATTERN_SIZE    300000
#define RB_HALT         0x08

static int checks, failures;

/* Where this program's own image is mounted ("" when it is the root itself). */
static const char *base = "";

/* A path inside our own image; the result is valid until the next call. */
static const char *
in_image(const char *path)
{
	static char buf[256];

	strcpy(buf, base);
	strcpy(buf + strlen(buf), path);
	return buf;
}

/* ---- the iOS root volume on the phone's flash as the root (boot-arg root_apfs=DEV) ---- */

/* the root is the iOS volume: its /sbin/launchd is Apple's, there is no launchd.ios */
static int flash_root_mode;

static void check(int ok, const char *what);
static int boot_number(const char *name, int fallback);

/* dst = a + b + c (each call's result only until the next) */
static const char *
join(const char *a, const char *b, const char *c)
{
	static char buf[1200];
	size_t la = strlen(a), lb = strlen(b), lc = strlen(c);

	if (la + lb + lc >= sizeof(buf)) {
		buf[0] = 0;
		return buf;
	}
	memcpy(buf, a, la);
	memcpy(buf + la, b, lb);
	memcpy(buf + la + lb, c, lc + 1);
	return buf;
}

/* The value of boot-arg NAME on the kernel's command line, or NULL. */
static const char *
boot_arg(const char *name)
{
	static char args[8192], value[128]; /* n03_f38_bootargs_8k */
	size_t len = sizeof(args) - 1, n = strlen(name);

	if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0) {
		return NULL;
	}
	args[len < sizeof(args) ? len : sizeof(args) - 1] = 0;
	for (char *p = args; *p;) {
		while (*p == ' ') {
			p++;
		}
		if (strncmp(p, name, n) == 0 && p[n] == '=') {
			size_t i = 0;

			for (p += n + 1; *p && *p != ' ' && i < sizeof(value) - 1; p++) {
				value[i++] = *p;
			}
			value[i] = 0;
			return value;
		}
		while (*p && *p != ' ') {
			p++;
		}
	}
	return NULL;
}

/* A directory of this image (or anything else) shown in place of one of the volume's: bindfs. */
static int
bind_dir(const char *from, const char *to)
{
	int ok = mount("bindfs", to, MNT_RDONLY, (void *)from) == 0;

	if (!ok) {
		printf("  bindfs %s on %s: %s\n", from, to, strerror(errno));
	}
	return ok;
}

/* An empty directory that is not on the volume, for a mount point (sysctl kern.apfs_synthetic). */
static int
synthetic_dir(const char *path)
{
	int ok = sysctlbyname("kern.apfs_synthetic", NULL, NULL, (void *)path, strlen(path)) == 0;

	if (!ok) {
		printf("  synthetic directory %s: %s\n", path, strerror(errno));
	}
	return ok;
}

/*
 * The applications that travel in this image, in the root's /Applications.
 *
 * The root is the resident system image (rd=md0, 2.7 GB) and is read only; the image we boot
 * (system-ru10.apfs and its neighbours) was built by somebody else and has none of our
 * applications -- no SelftestCamera.app, so LaunchServices has no bundle for
 * com.hakios.selftest.camera and SpringBoard refuses hakiostest://camera (TEST14/14R:
 * "registered, bundle (no bundle URL)": a nil bundleURL, no launchable bundle, not a bundle
 * whose URL was lost). DEVICE_APPS go into the system image when it is remade, which this host cannot do
 * (the cryptex and the dyld shared cache are not here), but they also travel in this small
 * image, and the volume cannot be written.
 *
 * So each bundle gets a synthetic directory in /Applications -- an entry the APFS volume does
 * not have, seen by lookup and by readdir of its parent, which is what the flash root already
 * uses for /redwood and /fw (kern.apfs_synthetic) -- and the bundle from this image is mounted
 * on it. LaunchServices walks /Applications at every boot and finds it at the path the
 * application's own bundle identity names.
 *
 * Not a union mount of this image's /Applications over the root's: this kernel's
 * getattrlistbulk has no union merge (bsd/vfs/vfs_attrlist.c), and APFS has no native bulk
 * read, so the kernel's readdir fallback would walk the covering bindfs alone and the volume's
 * own 166 applications would vanish from LaunchServices.
 */
static void
bind_applications(const char *to)
{
	char buf[8192], name[256], from[1200], at[400];
	struct stat st;
	off_t pos = 0;
	ssize_t n;
	int fd, apps = 0, bound = 0, there = 0;

	if (stat(in_image("/Applications"), &st) != 0 || (st.st_mode & S_IFMT) != S_IFDIR) {
		return;         /* an image that carries no applications of its own */
	}
	fd = open(in_image("/Applications"), O_RDONLY | O_DIRECTORY, 0);
	while (fd >= 0 && (n = getdirentries(fd, buf, sizeof(buf), &pos)) > 0) {
		for (char *p = buf; p < buf + n;) {
			struct dirent *de = (struct dirent *)(void *)p;
			size_t len = de->d_namlen;

			if (de->d_reclen == 0) {
				break;
			}
			p += de->d_reclen;
			if (len < 5 || len >= sizeof(name) || strncmp(de->d_name + len - 4, ".app", 4) != 0) {
				continue;
			}
			memcpy(name, de->d_name, len);
			name[len] = 0;
			apps++;
			strcpy(at, join(to, "/", name));
			if (stat(at, &st) == 0) {
				there++;        /* a system image that has this one already */
				continue;
			}
			strcpy(from, join(in_image("/Applications/"), name, ""));
			/* the bundle through the mount, as LaunchServices will read it: a mount that
			 * does not show its Info.plist is no application, whatever the mount said */
			if (synthetic_dir(at) && bind_dir(from, at) &&
			    stat(join(at, "/Info.plist", ""), &st) == 0) {
				bound++;
			}
		}
	}
	if (fd >= 0) {
		close(fd);
	}
	printf("  our applications: %d in %s, %d on the root already, %d mounted there\n",
	    apps, in_image("/Applications"), there, bound);
	if (apps > 0) {
		check(bound + there == apps, "our applications in /Applications");
	}
}

/*
 * root_apfs=DEV: the root is to be the iOS root volume on /dev/DEV -- the phone's flash, read
 * only.  The kernel has started off the boot volume of flashboot.apfs (the resident image, md0,
 * its first container: stage0, firmware, mount points; the OS cryptex with the dyld shared cache
 * is its second container) and stage0 has mounted this image on /redwood.  What the big system image changes in iOS (userland/build.sh) is put in place on
 * the volume instead, without writing to it:
 *   - our choice of launchd jobs instead of iOS's 500 (this image's LaunchDaemons, and
 *     nothing for NanoLaunchDaemons, LaunchAngels, nor xpc's launchd.plist, which launchd
 *     would read instead of the directory);
 *   - only our audio device among the audio server's plug-ins;
 *   - the applications iOS installs on its first boot (private/var/staged_system_apps)
 *     among the system's own in /Applications: another name for each there (a synthetic
 *     entry of the volume -- not a mount, which whatever registers the system's
 *     applications passed over), made before /private/var is covered by a memory
 *     filesystem.
 * Then the volume becomes the root (sysctl kern.hakios_switch_root) and the boot volume
 * goes to its /private/preboot, the cryptexes onto that volume's Cryptexes/OS and App: the iOS
 * volume's /System/Cryptexes/OS and App point to /private/preboot/Cryptexes/OS and App, and the
 * kernel takes a shared cache from the first.  This
 * image goes along with it, to /private/preboot/redwood, and is bound back on /redwood, a
 * synthetic directory of the volume.  The boot-args stay those of a RAM disk (rd=md0),
 * which is what launchd reads to leave out the boot tasks of a real device.
 */
#ifndef EINVAL
#define EINVAL 22
#endif
/*
 * Mount a cryptex on /private/preboot/Cryptexes/NAME: container C (",c=N") of md0, or, when md0 has
 * no such container (EINVAL: the RAM part of the boot is the boot volume alone), the same container
 * of the device the iOS volume came from.  Neither: said, and a check fails.
 */
static void
mount_cryptex(const char *name, const char *container, const char *flashdev)
{
	char at[64], spec[128], what[200];
	int err;

	strcpy(at, join("/private/preboot/Cryptexes/", name, ""));
	strcpy(spec, join("/dev/md0", container, ""));
	if (mount("apfs", at, MNT_RDONLY, (void *)spec) != 0) {
		err = errno;
		if (err != EINVAL) {
			printf("  the %s cryptex from %s: %s\n", name, spec, strerror(err));
		}
		strcpy(spec, join(flashdev, container, ""));
		if (mount("apfs", at, MNT_RDONLY, (void *)spec) != 0) {
			printf("  the %s cryptex from %s: %s\n", name, spec, strerror(errno));
			strcpy(what, join("the ", name, " cryptex: in neither md0 nor the flash"));
			check(0, what);
			return;
		}
	}
	strcpy(what, join("the ", name, " cryptex ("));
	strcpy(what, join(what, spec, ") on "));
	strcpy(what, join(what, at, ""));
	check(1, what);
}

/*
 * Metal's plug-in, with boot-arg metal=N (N != 0; the kernel's accelerator then names HakiosMetal,
 * iokit/Kernel/MiniIOMobileFramebuffer.cpp publishAccelerator). Metal opens EXTENSIONS/HakiosMetal.bundle,
 * and the root has none: the RAM system images (system-test22 ...) were made before it, and the iOS volume
 * on the flash is Apple's. So this image's bundle (lib/HakiosMetal.bundle, userland/build.sh METAL=1) gets
 * a synthetic entry there and is mounted on it, as the applications are (bind_applications); Apple's
 * bundles beside it stay. Without metal= nothing here is done and the root is as it always was.
 */
static void
bind_metal_plugin(const char *extensions)
{
	const char *metal = boot_arg("metal");
	char to[256];
	struct stat st;

	if (metal == NULL || metal[0] == 0 || strcmp(metal, "0") == 0) {
		return;
	}
	if (stat(in_image("/lib/HakiosMetal.bundle/HakiosMetal"), &st) != 0) {
		printf("  metal=%s, but this image has no Metal plug-in (lib/HakiosMetal.bundle: userland/build.sh METAL=1)\n",
		    metal);
		check(0, "the Metal plug-in in this image (metal=N)");
		return;
	}
	strcpy(to, join(extensions, "/HakiosMetal.bundle", ""));
	if (lstat(to, &st) == 0) {
		/* a system image made with it (vayu-dev's build.sh links it to /redwood/lib/HakiosMetal.bundle) */
		printf("  %s: the system image has it already\n", to);
		return;
	}
	check(synthetic_dir(to) && bind_dir(in_image("/lib/HakiosMetal.bundle"), to),
	    "the Metal plug-in in /System/Library/Extensions (metal=N)");
}

static void
flash_root(const char *dev)
{
	static char buf[8192];
	char devpath[96], name[256], from[800], to[400];
	struct stat fw_st;
	off_t pos = 0;
	ssize_t n;
	int fd, ok, apps = 0, bound = 0;

	printf("\n-- the iOS root volume on /dev/%s as the root --\n", dev);
	strcpy(devpath, join("/dev/", dev, ""));
	ok = mount("apfs", "/flash", MNT_RDONLY, devpath) == 0;
	if (!ok) {
		printf("  mount %s: %s\n", devpath, strerror(errno));
	}
	check(ok, "mount the iOS volume read only");
	if (!ok) {
		return;
	}
	check(synthetic_dir("/flash/redwood"), "a synthetic /redwood on it, for this image");
	check(bind_dir(in_image("/LaunchDaemons"), "/flash/System/Library/LaunchDaemons") &&
	    bind_dir(in_image("/empty"), "/flash/System/Library/NanoLaunchDaemons") &&
	    bind_dir(in_image("/empty"), "/flash/System/Library/LaunchAngels") &&
	    bind_dir(in_image("/xpc"), "/flash/System/Library/xpc"), "our launchd jobs, not iOS's");
	check(bind_dir(in_image("/hal"), "/flash/System/Library/Audio/Plug-Ins/HAL"),
	    "our audio device, not Apple's plug-ins");
	bind_metal_plugin("/flash/System/Library/Extensions");
	bind_applications("/flash/Applications");
	if (boot_number("vayu_cam_05x", 0) != 0) {
		check(bind_dir(in_image("/etc/cmcapture-d22-05x"),
		    "/flash/System/Library/PrivateFrameworks/CMCapture.framework/D22"),
		    "vayu_cam_05x=1: D22 AVCaptureSession.plist DualWide overlay");
	}
	if (stat("/fw", &fw_st) == 0) {
		/* the audio DSP's firmware and the speakers' configuration, from the RAM image as in a RAM boot */
		check(synthetic_dir("/flash/fw") && bind_dir("/fw", "/flash/fw"), "the firmware on /fw (adsp=1, sound=N)");
	}
	if (stat("/jb-bin", &fw_st) == 0) {
		/*
		 * The package manager's prefix is in the boot volume (/jb), and Sileo runs mv, cp, rm, mkdir
		 * and chmod from /bin, where iOS has df and ps alone (userland/build.sh, SILEO_BIN): the boot
		 * volume's jb-bin -- those five, links into the prefix -- over the volume's /bin as a union
		 * mount, through which what it does not have is found in the /bin below.
		 */
		ok = mount("bindfs", "/flash/bin", MNT_RDONLY | MNT_UNION, (void *)"/jb-bin") == 0;
		if (!ok) {
			printf("  bindfs /jb-bin on /flash/bin, union: %s\n", strerror(errno));
		}
		check(ok, "Sileo's programs in /bin, over the volume's own");
	}

	fd = open("/flash/private/var/staged_system_apps", O_RDONLY | O_DIRECTORY, 0);
	while (fd >= 0 && (n = getdirentries(fd, buf, sizeof(buf), &pos)) > 0) {
		for (char *p = buf; p < buf + n;) {
			struct dirent *de = (struct dirent *)(void *)p;
			size_t len = de->d_namlen;

			if (de->d_reclen == 0) {
				break;
			}
			p += de->d_reclen;
			if (len < 5 || len >= sizeof(name) || strncmp(de->d_name + len - 4, ".app", 4) != 0) {
				continue;
			}
			memcpy(name, de->d_name, len);
			name[len] = 0;
			apps++;
			/* another name for it in /Applications, on the same volume: no mount point to skip */
			strcpy(to, join("/flash/Applications/", name, "="));
			strcpy(from, join(to, "/flash/private/var/staged_system_apps/", name));
			if (synthetic_dir(from)) {
				bound++;
			}
		}
	}
	if (fd >= 0) {
		close(fd);
	}
	printf("  %d applications waiting to be installed, %d of them in /Applications\n", apps, bound);
	check(apps > 0 && bound == apps, "the first boot's applications in /Applications");

	ok = sysctlbyname("kern.hakios_switch_root", NULL, NULL, "/flash private/preboot", 22) == 0;
	if (!ok) {
		printf("  switching the root: %s\n", strerror(errno));
	}
	check(ok, "the iOS volume is the root, the RAM part of the boot on /private/preboot");
	if (!ok) {
		return;
	}
	chdir("/");
	/*
	 * The cryptexes, where iOS grafts them: the boot volume's empty Cryptexes/OS and Cryptexes/App,
	 * now /private/preboot/Cryptexes/OS and App, where the iOS volume's /System/Cryptexes/OS and App
	 * point (and the kernel takes a shared cache from the first, bsd/vm/vm_unix.c).  Each from md0 when
	 * the RAM part of the boot has it (flashboot.apfs: the second and third containers), else from
	 * the flash -- darwin, where Apple's images lie as they are after the iOS volume (containers 1 and 2
	 * of the root's own device).
	 */
	mount_cryptex("OS", ",c=1", devpath);
	mount_cryptex("App", ",c=2", devpath);
	check(bind_dir("/private/preboot/redwood", "/redwood"), "this image back on /redwood");
	flash_root_mode = 1;
}

static void
check(int ok, const char *what)
{
	checks++;
	if (!ok) {
		failures++;
	}
	printf("[%s] %s\n", ok ? " ok " : "FAIL", what);
}

/* Same formula as build.sh uses to generate the file. */
static unsigned char
pattern(unsigned long i)
{
	return (unsigned char)(i * 31 + (i >> 8));
}

static void
show_system(void)
{
	char type[32] = "?", release[32] = "?", machine[32] = "?", version[256] = "?";
	unsigned long long memsize = 0, pagesize = 0;
	int ncpu = 0;
	size_t len;

	len = sizeof(type), sysctlbyname("kern.ostype", type, &len, NULL, 0);
	len = sizeof(release), sysctlbyname("kern.osrelease", release, &len, NULL, 0);
	len = sizeof(version), sysctlbyname("kern.version", version, &len, NULL, 0);
	len = sizeof(machine), sysctlbyname("hw.machine", machine, &len, NULL, 0);
	len = sizeof(memsize), sysctlbyname("hw.memsize", &memsize, &len, NULL, 0);
	len = sizeof(pagesize), sysctlbyname("hw.pagesize", &pagesize, &len, NULL, 0);
	len = sizeof(ncpu), sysctlbyname("hw.ncpu", &ncpu, &len, NULL, 0);

	printf("%s %s %s\n%s\n", type, release, machine, version);
	printf("memory %llu MB, page size %llu, %d cpu\n\n", memsize >> 20, pagesize, ncpu);
	check(strcmp(type, "Darwin") == 0 && memsize != 0, "sysctl: kernel identifies itself");
}

static void
mode_string(unsigned mode, char *out)
{
	static const char bits[] = "rwxrwxrwx";

	out[0] = (mode & S_IFMT) == S_IFDIR ? 'd' : (mode & S_IFMT) == S_IFLNK ? 'l' :
	    (mode & S_IFMT) == S_IFCHR ? 'c' : (mode & S_IFMT) == S_IFBLK ? 'b' : (mode & S_IFMT) == S_IFSOCK ? 's' : '-';
	for (int i = 0; i < 9; i++) {
		out[1 + i] = (mode & (0400 >> i)) ? bits[i] : '-';
	}
	out[10] = 0;
}

/* ls -lR; returns the number of entries seen, or -1 */
static int
list_tree(const char *path, int depth)
{
	static char buf[8192];          /* one directory at a time: the contents are copied out before recursing */
	char names[32][64];
	int count = 0, subdirs = 0, total = 0;
	off_t position = 0;
	ssize_t n;
	int fd = open(path, O_RDONLY | O_DIRECTORY, 0);

	if (fd < 0) {
		printf("  %s: %s\n", path, strerror(errno));
		return -1;
	}
	while ((n = getdirentries(fd, buf, sizeof(buf), &position)) > 0) {
		for (ssize_t at = 0; at < n;) {
			struct dirent *de = (struct dirent *)(buf + at);
			char full[256], mode[12], target[128];
			struct stat st;

			at += de->d_reclen;
			if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
				continue;
			}
			strcpy(full, path);
			if (full[strlen(full) - 1] != '/') {
				strcpy(full + strlen(full), "/");
			}
			strcpy(full + strlen(full), de->d_name);
			if (lstat(full, &st) != 0) {
				printf("  %s: %s\n", full, strerror(errno));
				close(fd);
				return -1;
			}
			mode_string(st.st_mode, mode);
			printf("  %s %2u %8lld %s", mode, st.st_nlink, st.st_size, full);
			if ((st.st_mode & S_IFMT) == S_IFLNK) {
				ssize_t t = readlink(full, target, sizeof(target) - 1);

				target[t > 0 ? t : 0] = 0;
				printf(" -> %s", target);
			}
			printf("\n");
			count++;
			if (de->d_type == DT_DIR && depth > 0 && subdirs < 32 && strlen(full) < 64) {
				strcpy(names[subdirs++], full);
			}
		}
	}
	close(fd);
	if (n < 0) {
		return -1;
	}
	total = count;
	for (int i = 0; i < subdirs; i++) {
		int sub = list_tree(names[i], depth - 1);

		if (sub < 0) {
			return -1;
		}
		total += sub;
	}
	return total;
}

static void
test_files(void)
{
	static unsigned char buf[65536];
	char text[128];
	struct stat st;
	int fd, good;
	ssize_t n;
	unsigned long done;
	unsigned char *map;

	printf("\n-- read-only filesystem --\n");
	check(list_tree(*base ? base : "/", 3) >= 8, "walk our image (readdir, lstat, readlink)");
	check(stat("/usr/lib/dyld", &st) != 0 || st.st_size > 100000, "the system image has the dynamic linker");

	fd = open(in_image("/etc/motd"), O_RDONLY, 0);
	n = fd >= 0 ? read(fd, text, sizeof(text) - 1) : -1;
	text[n > 0 ? n : 0] = 0;
	close(fd);
	printf("  etc/motd: %s", text);
	check(n > 0 && strncmp(text, "Darwin", 6) == 0, "read a small file");

	check(stat("/tmp", &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR, "follow a symlink to a directory");
	check(open("/nonexistent", O_RDONLY, 0) < 0 && errno == 2, "missing file gives ENOENT");
	check(open(in_image("/etc/newfile"), O_WRONLY | O_CREAT, 0644) < 0 && errno == 30, "creating a file gives EROFS");

	fd = open(in_image("/share/pattern.bin"), O_RDONLY, 0);
	good = fd >= 0 && fstat(fd, &st) == 0 && st.st_size == PATTERN_SIZE;
	for (done = 0; good && done < PATTERN_SIZE; done += (unsigned long)n) {
		n = read(fd, buf, sizeof(buf));
		if (n <= 0) {
			good = 0;
			break;
		}
		for (ssize_t i = 0; i < n; i++) {
			if (buf[i] != pattern(done + (unsigned long)i)) {
				good = 0;
			}
		}
	}
	check(good && done == PATTERN_SIZE, "read a 300 KB file and verify every byte");

	good = fd >= 0 && lseek(fd, 123457, SEEK_SET) == 123457 && read(fd, buf, 1000) == 1000;
	for (int i = 0; good && i < 1000; i++) {
		good = buf[i] == pattern(123457 + (unsigned long)i);
	}
	check(good, "seek into the middle and read");

	map = fd >= 0 ? mmap(NULL, PATTERN_SIZE, PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
	good = map != MAP_FAILED;
	for (unsigned long i = 0; good && i < PATTERN_SIZE; i++) {
		good = map[i] == pattern(i);
	}
	check(good, "mmap the file and verify every byte (page-in)");
	if (map != MAP_FAILED) {
		munmap(map, PATTERN_SIZE);
	}
	close(fd);
}

static void
test_memory(void)
{
	const size_t size = 64u << 20, step = 4096;
	unsigned long *mem = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	int good = mem != MAP_FAILED;

	printf("\n-- memory --\n");
	for (size_t off = 0; good && off < size; off += step) {
		mem[off / sizeof(*mem)] = off ^ 0x5a5a5a5a5a5a5a5aUL;
	}
	for (size_t off = 0; good && off < size; off += step) {
		good = mem[off / sizeof(*mem)] == (off ^ 0x5a5a5a5a5a5a5a5aUL);
	}
	check(good, "64 MB of anonymous memory: touch every page, read it back");
	check(good && munmap(mem, size) == 0, "unmap it");
}

static void
test_processes(void)
{
	char program[128];
	char *argv[] = { program, "one", "two", NULL };
	char *envp[] = { "GREETING=hello from init", NULL };
	int status = 0, fds[2];
	char text[16] = "";
	pid_t pid;

	strcpy(program, in_image("/bin/child"));
	printf("\n-- processes --\n");
	pid = fork();
	if (pid == 0) {
		execve(argv[0], argv, envp);
		printf("  execve: %s\n", strerror(errno));
		_exit(127);
	}
	check(pid > 1, "fork");
	check(pid > 0 && wait4(pid, &status, 0, NULL) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 42,
	    "exec a second program from the image, collect its exit status");

	if (pipe(fds) == 0) {
		pid = fork();
		if (pid == 0) {
			close(fds[0]);
			write(fds[1], "ping", 4);
			_exit(0);
		}
		close(fds[1]);
		read(fds[0], text, sizeof(text) - 1);
		close(fds[0]);
		wait4(pid, &status, 0, NULL);
	}
	check(strcmp(text, "ping") == 0, "pipe from a child process");
}

/*
 * Present only in the image that carries the iOS dyld and shared cache:
 * an ordinary dynamically linked program.
 */
static void
test_dynamic(void)
{
	char program[128];
	char *argv[] = { program, "from", "init", NULL };
	char *envp[] = { "PATH=/bin:/usr/bin", "HOME=/", NULL };
	struct stat st;
	int status = 0;
	pid_t pid;

	strcpy(program, in_image("/bin/hello_dyn"));
	if (stat(argv[0], &st) != 0 || stat("/usr/lib/dyld", &st) != 0) {
		return;
	}
	printf("\n-- dynamic linking --\n");
	pid = fork();
	if (pid == 0) {
		execve(argv[0], argv, envp);
		printf("  execve: %s\n", strerror(errno));
		_exit(127);
	}
	if (pid > 0 && wait4(pid, &status, 0, NULL) == pid) {
		if (WIFEXITED(status)) {
			printf("  %s exited with status %d\n", argv[0], WEXITSTATUS(status));
		} else {
			printf("  %s was killed by signal %d\n", argv[0], WTERMSIG(status));
		}
	}
	check(pid > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 7, "run a program through dyld and the shared cache");
}

/* One line of the skeleton list: fields are separated by tabs. Returns the number of fields found. */
static int
split_tabs(char *line, char **fields, int max)
{
	int n = 0;

	while (n < max) {
		fields[n++] = line;
		line = strchr(line, '\t');
		if (line == NULL) {
			break;
		}
		*line++ = 0;
	}
	return n;
}

static long
parse_number(const char *text, int radix)
{
	long value = 0;

	for (; *text >= '0' && *text < '0' + radix; text++) {
		value = value * radix + (*text - '0');
	}
	return value;
}

/*
 * /private/var is an empty directory of the read-only root: give it a
 * memory-backed filesystem and the directories a system expects there.
 * (/tmp is a symlink to /private/var/tmp, as on iOS.)
 */
static int
copy_file(const char *from, const char *to, int mode, int uid, int gid)
{
	static char buf[4096];
	int in = open(from, O_RDONLY, 0), out, ok = 0;
	ssize_t n;

	if (in < 0) {
		return 0;
	}
	out = open(to, O_WRONLY | O_CREAT | O_TRUNC, mode);
	if (out >= 0) {
		ok = 1;
		while ((n = read(in, buf, sizeof(buf))) > 0) {
			ok = ok && write(out, buf, (size_t)n) == n;
		}
		close(out);
		ok = ok && n == 0 && chmod(to, mode) == 0 && chown(to, uid, gid) == 0;
	}
	close(in);
	return ok;
}

/*
 * Everything under a directory to one owner: the user's corner of the prefix belongs to mobile, and
 * what an application of the prefix makes there later (caches, databases) must belong to it too.
 */
static int
own_tree(const char *path, int uid)
{
	char buf[4096], child[512];
	struct stat st;
	off_t position = 0;
	ssize_t n;
	int ok, fd;

	/*
	 * A link is left alone: there is no lchown here, and the only links in a grafted tree point
	 * into the image, which is read only (the user's corner is copied for real, GRAFT_COPY).
	 */
	if (lstat(path, &st) != 0 || (st.st_mode & S_IFMT) == S_IFLNK) {
		return 1;
	}
	ok = chown(path, uid, uid) == 0;
	if ((st.st_mode & S_IFMT) != S_IFDIR) {
		return ok;
	}
	if ((fd = open(path, O_RDONLY | O_DIRECTORY, 0)) < 0) {
		return ok;
	}
	while ((n = getdirentries(fd, buf, sizeof(buf), &position)) > 0) {
		for (ssize_t at = 0; at < n; at += ((struct dirent *)(buf + at))->d_reclen) {
			const char *name = ((struct dirent *)(buf + at))->d_name;

			if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
				continue;
			}
			if (strlen(path) + strlen(name) + 2 > sizeof(child)) {
				continue;
			}
			strcpy(child, path);
			strcpy(child + strlen(child), "/");
			strcpy(child + strlen(child), name);
			ok = own_tree(child, uid) && ok;
		}
	}
	close(fd);
	return ok;
}

/*
 * A system group container, /private/var/containers/Shared/SystemGroup/<UUID>, is a container that
 * several applications of the system share. containermanagerd makes it, and on iOS the sandbox --
 * not the Unix mode -- decides who may use it. This system has no sandbox, so a daemon that runs
 * as mobile gets the plain DAC answer, and the mode containermanagerd left is the one that counts.
 *
 * bluetoothd is one such daemon, and its own word for the result is in the log:
 *     Could not create directory at path ".../A6DFCA60-.../Library/Database" with error ...
 *     Failed to create 'paired devices' cache at ".../com.apple.MobileBluetooth.ledevices.paired.db"
 *         with error 10 (disk I/O error, 3338)          (SQLite: SQLITE_IOERR_ACCESS on EACCES)
 *     Failed to load device caches - device information will not be persisted
 * and from then on, for every advertising report the controller sends,
 *     Ignoring non-paired device address "Public ..." as the protected cache has not been loaded
 * so no device is ever made and Settings -> Bluetooth lists nothing. The chip is not at fault:
 * in the morning9 run the kernel logged 19 LE Advertising Reports and Server.LE.Scan counted the
 * same 19, and 0 of them reached an application.
 *
 * Give every system group container, its Library and its Library/Database back to mobile as 0755,
 * and print what was there: the next boot's log then says the modes either way.
 */
static void
repair_one(const char *path, int take_owner, int *seen, int *repaired)
{
	struct stat st;
	int mode_fixed = 0, owner_fixed = 0;

	if (lstat(path, &st) != 0) {
		return;                 /* a container that has not been made in this boot (or at all) */
	}
	printf("  %s: mode %04o uid %u gid %u\n", path, st.st_mode & 07777, (unsigned)st.st_uid,
	    (unsigned)st.st_gid);
	(*seen)++;
	if ((st.st_mode & S_IFMT) != S_IFDIR) {
		return;
	}
	if ((st.st_mode & 07777) != 0755) {
		if (chmod(path, 0755) == 0) {
			mode_fixed = 1;
		} else {
			printf("  %s: chmod: %s\n", path, strerror(errno));
		}
	}
	/*
	 * The container itself keeps the owner containermanagerd gave it (its own bookkeeping is
	 * about that); what bluetoothd has to write, Library and Library/Database, becomes mobile's.
	 */
	if (take_owner && (st.st_uid != 501 || st.st_gid != 501)) {
		if (chown(path, 501, 501) == 0) {
			owner_fixed = 1;
		} else {
			printf("  %s: chown: %s\n", path, strerror(errno));
		}
	}
	if (mode_fixed || owner_fixed) {
		(*repaired)++;
		printf("  -> %s%s%s\n", mode_fixed ? "0755" : "",
		    mode_fixed && owner_fixed ? " " : "", owner_fixed ? "501:501" : "");
	}
}

/*
 * The three directories above the containers keep their owner (root, as init makes them) but have
 * to be searchable by mobile; print them so a log says where a denied path stops.
 */
static void
repair_parent(const char *path)
{
	struct stat st;

	if (lstat(path, &st) != 0) {
		printf("  %s: %s\n", path, strerror(errno));
		return;
	}
	printf("  %s: mode %04o uid %u gid %u\n", path, st.st_mode & 07777, (unsigned)st.st_uid,
	    (unsigned)st.st_gid);
	if ((st.st_mode & S_IFMT) == S_IFDIR && (st.st_mode & 07777) != 0755) {
		printf("  %s: chmod 0755: %s\n", path,
		    chmod(path, 0755) == 0 ? "done" : strerror(errno));
	}
}

static void
repair_system_groups(void)
{
	static char buf[4096];
	static const char *const group = "/private/var/containers/Shared/SystemGroup";
	static const char *const above[] = {
		"/private/var/containers",
		"/private/var/containers/Shared",
		"/private/var/containers/Shared/SystemGroup",
	};
	char child[512], library[640];
	struct dirent *de;
	struct stat st;
	off_t position = 0;
	ssize_t n;
	int fd, seen = 0, repaired = 0;

	for (unsigned i = 0; i < sizeof(above) / sizeof(above[0]); i++) {
		repair_parent(above[i]);
	}
	fd = open(group, O_RDONLY | O_DIRECTORY, 0);
	if (fd < 0) {
		printf("  %s: %s: no system group yet\n", group, strerror(errno));
		return;
	}
	while ((n = getdirentries(fd, buf, sizeof(buf), &position)) > 0) {
		for (ssize_t at = 0; at < n; at += ((struct dirent *)(buf + at))->d_reclen) {
			de = (struct dirent *)(buf + at);
			if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
				continue;
			}
			if (strlen(group) + strlen(de->d_name) + 2 > sizeof(child)) {
				continue;
			}
			strcpy(child, group);
			strcpy(child + strlen(child), "/");
			strcpy(child + strlen(child), de->d_name);
			repair_one(child, 0, &seen, &repaired);
			/* the database bluetoothd makes sits below Library, and Library must be writable too */
			if (lstat(child, &st) != 0 || (st.st_mode & S_IFMT) != S_IFDIR) {
				continue;
			}
			strcpy(library, child);
			strcpy(library + strlen(library), "/Library");
			if (lstat(library, &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR) {
				repair_one(library, 1, &seen, &repaired);
				strcpy(library + strlen(library), "/Database");
				if (lstat(library, &st) == 0) {
					repair_one(library, 1, &seen, &repaired);
				}
			}
		}
	}
	close(fd);
	printf("  %d system group path(s) seen, %d made 0755 (Library and Database also mobile's)\n",
	    seen, repaired);
}

/* n03_f38_container_dac_repair */
static vayu_f38_store_policy_t
init_f38_store_policy(void)
{
	static char args[VAYU_F38_BOOTARGS_BUF];
	size_t len = sizeof(args) - 1;
	if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0) {
		args[0] = 0;
	} else {
		args[len < sizeof(args) ? len : sizeof(args) - 1] = 0;
	}
	return vayu_f38_store_policy(args);
}

static void
repair_f38_path(const char *path, int *seen, int *repaired)
{
	struct stat st;
	vayu_container_path_kind_t kind = vayu_container_path_kind(path);
	uint32_t want_uid = 0, want_gid = 0, want_mode = 0;
	int changed = 0;

	if (kind == VAYU_CPATH_NONE || lstat(path, &st) != 0) {
		return;
	}
	(*seen)++;
	if (!vayu_container_desired_dac(kind, st.st_uid, st.st_gid, st.st_mode,
	    &want_uid, &want_gid, &want_mode)) {
		return;
	}
	if (want_uid != st.st_uid || want_gid != st.st_gid) {
		if (chown(path, (int)want_uid, (int)want_gid) == 0) {
			changed = 1;
		}
	}
	if (want_mode != (uint32_t)(st.st_mode & 07777u)) {
		if (chmod(path, (int)want_mode) == 0) {
			changed = 1;
		}
	}
	if (changed) {
		(*repaired)++;
		printf("  f38-dac: %s -> %04o %u:%u (was %04o %u:%u)\n", path,
		    (unsigned)want_mode, (unsigned)want_uid, (unsigned)want_gid,
		    (unsigned)(st.st_mode & 07777u), (unsigned)st.st_uid, (unsigned)st.st_gid);
	}
}

static void
repair_f38_container_tree(const char *root_dir, int *seen, int *repaired)
{
	static char buf[4096];
	static const char *const subdirs[] = {
		"Library", "Library/Caches", "Library/Preferences", "Library/Database", "tmp",
	};
	static const char *const dbfiles[] = {
		"Library/Caches/Cache.db", "Library/Caches/Cache.db-wal",
		"Library/Caches/Cache.db-shm", "Library/Caches/Cache.db-journal",
	};
	char child[512], sub[768];
	off_t pos = 0;
	ssize_t n;
	int fd = open(root_dir, O_RDONLY | O_DIRECTORY, 0);

	if (fd < 0) {
		return;
	}
	while ((n = getdirentries(fd, buf, sizeof(buf), &pos)) > 0) {
		for (ssize_t at = 0; at < n;) {
			struct dirent *de = (struct dirent *)(void *)(buf + at);
			if (de->d_reclen == 0) {
				break;
			}
			at += de->d_reclen;
			if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
				continue;
			}
			if (strlen(root_dir) + strlen(de->d_name) + 2 > sizeof(child)) {
				continue;
			}
			strcpy(child, root_dir);
			strcpy(child + strlen(child), "/");
			strcpy(child + strlen(child), de->d_name);
			repair_f38_path(child, seen, repaired);
			for (unsigned i = 0; i < sizeof(subdirs) / sizeof(subdirs[0]); i++) {
				if (strlen(child) + strlen(subdirs[i]) + 2 < sizeof(sub)) {
					strcpy(sub, child);
					strcpy(sub + strlen(sub), "/");
					strcpy(sub + strlen(sub), subdirs[i]);
					repair_f38_path(sub, seen, repaired);
				}
			}
			for (unsigned i = 0; i < sizeof(dbfiles) / sizeof(dbfiles[0]); i++) {
				if (strlen(child) + strlen(dbfiles[i]) + 2 < sizeof(sub)) {
					strcpy(sub, child);
					strcpy(sub + strlen(sub), "/");
					strcpy(sub + strlen(sub), dbfiles[i]);
					repair_f38_path(sub, seen, repaired);
				}
			}
		}
	}
	close(fd);
}

static void
repair_system_data_containers_f38(void)
{
	static const char *const parents[] = {
		"/private/var/tmp",
		"/private/var/containers",
		"/private/var/containers/Data",
		"/private/var/containers/Data/System",
		"/private/var/containers/Shared",
		"/private/var/containers/Shared/SystemGroup",
	};
	vayu_f38_store_policy_t pol = init_f38_store_policy();
	int seen = 0, repaired = 0;

	if (!pol.container_dac_fix) {
		return;
	}
	printf("\n-- f38 system container DAC repair (vayu_container_dac_fix=1) --\n");
	for (unsigned i = 0; i < sizeof(parents) / sizeof(parents[0]); i++) {
		repair_f38_path(parents[i], &seen, &repaired);
	}
	repair_f38_container_tree("/private/var/containers/Data/System", &seen, &repaired);
	repair_f38_container_tree("/private/var/containers/Shared/SystemGroup", &seen, &repaired);
	printf("  f38-dac: %d container path(s) checked, %d repaired\n", seen, repaired);
}

/*
 * The rootless prefix of a package manager, /var/jb: the Procursus bootstrap with Sileo in it
 * (tools/mk-jb.sh) rides in the system image as /jb (or in the boot volume, /private/preboot/jb,
 * with the root on the flash), an APFS image that cannot be written to, while dpkg and apt must be
 * able to write anywhere in their own prefix.
 *
 * Copying all 124 MB of it into the memory filesystem is more than this machine has to spare (the
 * system image is already 2.8 GB of its 4.3 GB), so the prefix is grafted instead: every directory
 * is made for real, and every file and link in it becomes a symbolic link to its twin in /jb. The
 * directories are then writable -- a package that puts a file in /var/jb/usr/bin puts it in memory,
 * next to the links -- while the 114 MB of programs and libraries stay where they are, read only
 * and shared. What dpkg and apt write over rather than beside (their databases and settings) is
 * copied for real: GRAFT_COPY below.
 */
static int
copy_tree(const char *from, const char *to, int *files)
{
	char buf[4096], f[512], t[512], target[512];
	struct stat st;
	off_t position = 0;
	ssize_t n;
	int ok = 1, fd, mode;

	/* The mode of this directory, kept aside: st is used for its entries below. */
	if (lstat(from, &st) != 0) {
		return 0;
	}
	mode = st.st_mode & 07777;
	if (mkdir(to, mode) != 0 || chown(to, 0, 0) != 0) {
		return 0;
	}
	if ((fd = open(from, O_RDONLY | O_DIRECTORY, 0)) < 0) {
		return 0;
	}
	while (ok && (n = getdirentries(fd, buf, sizeof(buf), &position)) > 0) {
		for (ssize_t at = 0; ok && at < n; at += ((struct dirent *)(buf + at))->d_reclen) {
			const char *name = ((struct dirent *)(buf + at))->d_name;

			if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
				continue;
			}
			if (strlen(from) + strlen(name) + 2 > sizeof(f) || strlen(to) + strlen(name) + 2 > sizeof(t)) {
				printf("  %s/%s: the path is too long\n", from, name);
				ok = 0;
				break;
			}
			strcpy(f, from);
			strcpy(f + strlen(f), "/");
			strcpy(f + strlen(f), name);
			strcpy(t, to);
			strcpy(t + strlen(t), "/");
			strcpy(t + strlen(t), name);
			if (lstat(f, &st) != 0) {
				ok = 0;
			} else if ((st.st_mode & S_IFMT) == S_IFDIR) {
				ok = copy_tree(f, t, files);
			} else if ((st.st_mode & S_IFMT) == S_IFLNK) {
				ssize_t length = readlink(f, target, sizeof(target) - 1);

				target[length > 0 ? length : 0] = 0;
				ok = length > 0 && symlink(target, t) == 0;
				(*files)++;
			} else {
				ok = copy_file(f, t, st.st_mode & 07777, 0, 0);
				(*files)++;
			}
			if (!ok) {
				printf("  %s: %s\n", f, strerror(errno));
			}
		}
	}
	close(fd);
	return ok && chmod(to, mode) == 0;
}

/* The parts of the prefix that are written over, not just added to, and so are copied for real. */
static const char *const graft_copy[] = { "Library", "etc", "var", "tmp" };

static int
graft_tree(const char *from, const char *to, int top, int *made, int *linked)
{
	char buf[4096], f[512], t[512];
	struct stat st;
	off_t position = 0;
	ssize_t n;
	int ok = 1, fd, mode;

	/* The mode of this directory, kept aside: st is used for its entries below. */
	if (lstat(from, &st) != 0) {
		return 0;
	}
	mode = st.st_mode & 07777;
	if (mkdir(to, mode) != 0 || chown(to, 0, 0) != 0) {
		return 0;
	}
	(*made)++;
	if ((fd = open(from, O_RDONLY | O_DIRECTORY, 0)) < 0) {
		return 0;
	}
	while (ok && (n = getdirentries(fd, buf, sizeof(buf), &position)) > 0) {
		for (ssize_t at = 0; ok && at < n; at += ((struct dirent *)(buf + at))->d_reclen) {
			const char *name = ((struct dirent *)(buf + at))->d_name;
			int copy_it = 0;

			if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
				continue;
			}
			if (strlen(from) + strlen(name) + 2 > sizeof(f) || strlen(to) + strlen(name) + 2 > sizeof(t)) {
				printf("  %s/%s: the path is too long\n", from, name);
				ok = 0;
				break;
			}
			strcpy(f, from);
			strcpy(f + strlen(f), "/");
			strcpy(f + strlen(f), name);
			strcpy(t, to);
			strcpy(t + strlen(t), "/");
			strcpy(t + strlen(t), name);
			for (unsigned i = 0; top && i < sizeof(graft_copy) / sizeof(graft_copy[0]); i++) {
				copy_it = copy_it || strcmp(name, graft_copy[i]) == 0;
			}
			if (lstat(f, &st) != 0) {
				ok = 0;
			} else if (copy_it) {
				ok = copy_tree(f, t, linked);
			} else if ((st.st_mode & S_IFMT) == S_IFDIR) {
				ok = graft_tree(f, t, 0, made, linked);
			} else {
				ok = symlink(f, t) == 0;
				(*linked)++;
			}
			if (!ok) {
				printf("  %s: %s\n", f, strerror(errno));
			}
		}
	}
	close(fd);
	return ok && chmod(to, mode) == 0;
}

/*
 * A configuration file read whole into a fixed buffer, and loudly when it does not fit.
 *
 * Three places here read a file of ours this way, and all three used to do it with one
 * read() and no check at all, so a file longer than its buffer simply lost its tail. What
 * that looks like is different every time and never looks like a short read: half a program
 * name handed to kern.exec_inject, which then matches nothing and the insertion quietly does
 * not happen; directories of /private/var that are merely absent, which is what cost the
 * package manager's work a long hunt for a missing /var/mobile/tmp; job lines that do not
 * run, which reads as a test that found nothing.
 *
 * The loop matters as much as the size: read() is allowed to return less than it was asked
 * for without being at the end of the file, so a single read() is not enough even when the
 * file does fit. The buffers are still fixed -- this is an init with no allocator worth the
 * name -- but a file that does not fit now says so instead of going quiet.
 *
 * The length, or -1 if there is no such file.
 */
static ssize_t
read_whole(const char *path, char *buf, size_t size)
{
	int fd = open(path, O_RDONLY, 0);
	size_t got = 0;
	ssize_t n;
	char over;

	if (fd < 0) {
		return -1;
	}
	while (got < size - 1 && (n = read(fd, buf + got, size - 1 - got)) > 0) {
		got += (size_t)n;
	}
	/* one byte left to read means the buffer ended, not the file */
	if (got == size - 1 && read(fd, &over, 1) > 0) {
		printf("init: %s does not fit in %zu bytes: the rest of it is not used\n", path, size - 1);
	}
	close(fd);
	buf[got] = 0;
	return (ssize_t)got;
}

/* var_hfs=1: /private/var as HFS Plus on the flash, the volume filled once and kept (src/var_hfs.h) */
#include "var_hfs.h"

static void
mount_writable(void)
{
	static char skeleton[16384];
	static const char *const markers[] = { "/private/var/db/diagnostics/.migrated",
		                               "/private/var/db/diagnostics/timesync/.migrated", "/private/var/db/uuidtext/.migrated" };
	int ok, fd, made = 0, files = 0;
	const char *jb, *strict;
	struct stat st;

	printf("\n-- writable filesystem --\n");
	ok = var_hfs_mount() != VAR_IN_MEMORY || mount("ramfs", "/private/var", 0, NULL) == 0;
	if (!ok) {
		printf("  mount: %s\n", strerror(errno));
	}
	check(ok, var_volume != VAR_IN_MEMORY ? "mount the data volume on /private/var (HFS Plus, on the flash)" :
	    "mount a memory filesystem on /private/var");
	strict = boot_arg("var_hfs_strict");
	if (var_hfs_failed && strict != NULL && strcmp(strict, "1") == 0) {
		/* var_hfs_strict=1: no iOS on a memory filesystem in place of the data volume that did not mount */
		printf("\n=== init: the data volume on the flash did not mount (var_hfs_strict=1): iOS is not started ===\n"
		    "=== the recovery: the command port (recovery), or the phone's buttons ===\n");
		sync();
		for (;;) {
			usleep(60 * 1000000);
		}
	}

	/* the directories of the data volume, as listed in the template that ships with iOS (sysimage/mkvarskel.py) */
	read_whole(in_image("/etc/var.skel"), skeleton, sizeof(skeleton));
	for (char *line = skeleton; ok && *line;) {
		char *end = strchr(line, '\n'), *f[6];
		int count;

		if (end) {
			*end = 0;
		}
		count = split_tabs(line, f, 6);
		if (count == 5 && f[0][0] == 'd') {
			int mode = (int)parse_number(f[1], 8);

			/* (one the volume on the flash has from an earlier boot stays as that boot left it) */
			ok = mkdir(f[4], mode) == 0 ? chmod(f[4], mode) == 0 &&
			    chown(f[4], (int)parse_number(f[2], 10), (int)parse_number(f[3], 10)) == 0 :
			    var_volume == VAR_ON_FLASH && errno == EEXIST;
			if (!ok) {
				printf("  %s: %s\n", f[4], strerror(errno));
			}
			made++;
		} else if (count == 3 && f[0][0] == 'l') {
			symlink(f[1], f[2]);
		} else if (count == 6 && f[0][0] == 'f' && !(var_volume == VAR_ON_FLASH && lstat(f[4], &st) == 0)) {
			/* a file of ours to start with (build.sh: the var/ directory): mode, owner, group, path, source in the image */
			if (!copy_file(in_image(f[5]), f[4], (int)parse_number(f[1], 8), (int)parse_number(f[2], 10),
			    (int)parse_number(f[3], 10))) {
				printf("  %s: %s\n", f[4], strerror(errno));
			}
			files++;
		}
		if (!end) {
			break;
		}
		line = end + 1;
	}
	/*
	 * logd takes a log directory without this marker for one left by an
	 * older system, to be converted by logd_helper; these are brand new.
	 */
	for (unsigned i = 0; ok && i < sizeof(markers) / sizeof(markers[0]); i++) {
		fd = open(markers[i], O_WRONLY | O_CREAT, 0644);
		ok = fd >= 0 && chown(markers[i], 272, 272) == 0;
		close(fd);
	}
	printf("  %d directories, %d files\n", made, files);
	check(ok && made > 50, "create the directories of the data volume");

	/*
	 * and the package manager's prefix, when the image was built with one (tools/mk-jb.sh): /jb of
	 * the system image in RAM, or, with the iOS volume on the flash as the root, /private/preboot/jb
	 * -- the boot volume, where a rootless jailbreak on an iPhone keeps its Procursus too
	 * (/var/jb leads into /private/preboot there)
	 */
	jb = stat("/jb", &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR ? "/jb" :
	    stat("/private/preboot/jb", &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR ? "/private/preboot/jb" : NULL;
	if (ok && jb != NULL) {
		const char *to = "/private/var/jb";
		int dirs = 0, entries = 0, grafted, users = 0;

		/*
		 * With the root on the flash, the prefix's writable copy goes into a memory filesystem of its own
		 * on the boot volume's jb-rw, as procursus, and /var/jb is a link to it: where /var/jb leads on
		 * an iPhone with a rootless jailbreak, into /private/preboot. LaunchServices registers an
		 * application from there, and from /private/var not at all -- everything a package put in
		 * /var/jb/Applications was "Unable to register", with nothing on the files even looked at.
		 */
		if (strcmp(jb, "/private/preboot/jb") == 0 && stat("/private/preboot/jb-rw", &st) == 0) {
			if (mount("ramfs", "/private/preboot/jb-rw", 0, NULL) == 0 &&
			    symlink("/private/preboot/jb-rw/procursus", "/private/var/jb") == 0) {
				to = "/private/preboot/jb-rw/procursus";
			} else {
				printf("  the prefix on /private/preboot/jb-rw: %s\n", strerror(errno));
			}
		}
		grafted = graft_tree(jb, to, 1, &dirs, &entries);

		/*
		 * All of it belongs to root, as it does on a phone, but for the user's corner of it: an
		 * application of the prefix runs as mobile and keeps its data there (Sileo's database).
		 */
		static const char *const mobiles[] = { "/private/var/jb/var/mobile", "/private/var/jb/var/mobile/Library",
			                               "/private/var/jb/var/mobile/Library/Caches",
			                               "/private/var/jb/var/mobile/Library/Preferences",
			                               "/private/var/jb/var/mobile/Documents",
			                               /*
			                                * Sileo keeps the indexes of its repositories apart from
			                                * apt's own (it runs apt with -oDir::State::lists=
			                                * sileolists/), and it is mobile who writes them.
			                                */
			                               "/private/var/jb/var/lib/apt/sileolists",
			                               "/private/var/jb/var/lib/apt/sileolists/partial" };

		for (unsigned i = 0; i < sizeof(mobiles) / sizeof(mobiles[0]); i++) {
			mkdir(mobiles[i], 0755);
			grafted = chown(mobiles[i], 501, 501) == 0 && grafted;
		}
		grafted = own_tree("/private/var/jb/var/mobile", 501) && grafted;
		/*
		 * The prefix's own user database. Its programs do not ask iOS who a user is: they are
		 * built against libiosexec, which carries an ie_getpwnam of its own and reads
		 * /var/jb/etc/pwd.db -- a Berkeley database that pwd_mkdb makes from master.passwd and
		 * that the bootstrap does not ship, only the text it is made from. Without it every
		 * program of the prefix answers "no such user": an sshd from here refused every login
		 * with "Invalid user root" while iOS's own /bin/ps resolved users perfectly -- and the
		 * asymmetry is exactly this, not anything about iOS's own database or the launchd domain
		 * its server sits in, because a program of the prefix never asks iOS at all. The
		 * writable copy of the prefix is new at every boot, so the database is made at every
		 * boot; it takes milliseconds.
		 */
		if (stat("/private/var/jb/usr/sbin/pwd_mkdb", &st) == 0) {
			char *argv[] = { "/var/jb/usr/sbin/pwd_mkdb", "-p", "/var/jb/etc/master.passwd", NULL };
			char *envp[] = { "PATH=/var/jb/usr/sbin:/var/jb/usr/bin:/usr/bin:/bin", NULL };
			int status = 0;
			pid_t pid = fork();

			if (pid == 0) {
				execve(argv[0], argv, envp);
				_exit(127);
			}
			if (pid > 0 && wait4(pid, &status, 0, NULL) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
				users = 1;
			}
		}
		printf("  /var/jb from %s, in %s: %d directories, %d files and links%s\n", jb, to, dirs, entries,
		    users ? ", users resolvable" : "");
		check(grafted, "graft the package manager's prefix onto the data volume");
	}
}

/*
 * What the last boot left in /private/var, back out of the phone's flash (var_store=1): the
 * memory filesystem is empty at every boot, so everything iOS writes -- the home screen's layout,
 * the applications' own data, the snapshots and the baked wallpaper -- would otherwise be new
 * again every time. userland/src/var_store.c keeps a copy in the partition darwin, past the iOS
 * volume and the cryptexes, and puts it back here, over the skeleton: a name the skeleton has and
 * the store has too comes out as the store has it. A store that is not there or does not check
 * out leaves what the skeleton made, and the boot goes on either way -- so a bad store cannot
 * keep the phone from starting.
 */
/* f39 (M04): ensure DCIM/100APPLE (mobile:mobile 0755) + Control Center Screen Recording tile */
static void
vayu_f39_prepare_replay_cc(void)
{
	if (boot_number("vayu_f39", 0) == 0 && boot_number("vayu_cc_screenrec", 0) == 0) {
		return;
	}
	static const char *const dirs[] = {
		"/private/var/mobile/Media",
		"/private/var/mobile/Media/DCIM",
		VAYU_DCIM_100APPLE_PATH,
		"/private/var/mobile/Library",
		"/private/var/mobile/Library/ControlCenter",
	};
	for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		(void)mkdir(dirs[i], 0755);
		(void)chmod(dirs[i], 0755);
		(void)chown(dirs[i], 501, 501);
	}
	{
		char existing[16384];
		char merged[16384];
		size_t existing_len = 0, merged_len = 0;
		long rd = (long)read_whole(VAYU_CC_PLIST_PATH, existing, sizeof(existing) - 1);
		if (rd > 0) {
			existing_len = (size_t)rd;
			existing[existing_len] = '\0';
		}
		int st = vayu_cc_merge_screenrec_xml(existing_len > 0 ? existing : NULL, existing_len,
		    merged, sizeof(merged), &merged_len);
		if (st == VAYU_CC_MERGE_CREATED || st == VAYU_CC_MERGE_INSERTED || st == VAYU_CC_MERGE_UNHIDDEN) {
			int fd = open(VAYU_CC_PLIST_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
			if (fd >= 0) {
				(void)write(fd, merged, merged_len);
				close(fd);
				(void)chmod(VAYU_CC_PLIST_PATH, 0644);
				(void)chown(VAYU_CC_PLIST_PATH, 501, 501);
				printf("init: f39: ModuleConfiguration.plist updated (status=%d, %zu B)\n", st, merged_len);
			}
		} else {
			printf("init: f39: ModuleConfiguration.plist unchanged (status=%d)\n", st);
		}
	}
}

static void
restore_var(void)
{
	const char *wanted = boot_arg("var_store");
	char *argv[3];
	int status = 0;
	pid_t pid;

	if (var_volume != VAR_IN_MEMORY) {
		var_hfs_fill();         /* the volume on the flash has the last boot's already; a new one is filled once */
		return;
	}
	if (wanted == NULL || strcmp(wanted, "1") != 0) {
		return;
	}
	printf("\n-- the data volume of the last boot --\n");
	argv[0] = (char *)in_image("/bin/var_store");
	argv[1] = (char *)"load";
	argv[2] = NULL;
	pid = fork();
	if (pid == 0) {
		execve(argv[0], argv, environ);
		printf("  %s: %s\n", argv[0], strerror(errno));
		_exit(127);
	}
	if (pid < 0 || wait4(pid, &status, 0, NULL) != pid || !WIFEXITED(status)) {
		printf("  var_store did not run\n");
	}
}

static int
count_entries(const char *path)
{
	static char buf[4096];
	off_t position = 0;
	ssize_t n;
	int count = 0, fd = open(path, O_RDONLY | O_DIRECTORY, 0);

	if (fd < 0) {
		return -1;
	}
	while ((n = getdirentries(fd, buf, sizeof(buf), &position)) > 0) {
		for (ssize_t at = 0; at < n; at += ((struct dirent *)(buf + at))->d_reclen) {
			const char *name = ((struct dirent *)(buf + at))->d_name;

			count += strcmp(name, ".") != 0 && strcmp(name, "..") != 0;
		}
	}
	close(fd);
	return n < 0 ? -1 : count;
}

static void
test_writable(void)
{
	static unsigned char buf[65536];
	const unsigned long total = 100000;
	struct sockaddr_un sun = { .sun_len = sizeof(sun), .sun_family = AF_UNIX, .sun_path = "/tmp/t/socket" };
	struct stat st;
	char text[64];
	unsigned char *map;
	unsigned long done;
	int fd, fd2, good, s;
	ssize_t n;

	if (mkdir("/tmp/t", 0755) != 0) {
		return;         /* no writable filesystem in this configuration */
	}
	printf("\n-- writing files --\n");

	fd = open("/tmp/t/file", O_RDWR | O_CREAT | O_EXCL, 0644);
	good = fd >= 0;
	for (done = 0; good && done < total; done += (unsigned long)n) {
		unsigned long piece = total - done < 7777 ? total - done : 7777;

		for (unsigned long i = 0; i < piece; i++) {
			buf[i] = pattern(done + i);
		}
		n = write(fd, buf, piece);
		good = n == (ssize_t)piece;
	}
	good = good && fstat(fd, &st) == 0 && st.st_size == (off_t)total && lseek(fd, 0, SEEK_SET) == 0;
	for (done = 0; good && done < total; done += (unsigned long)n) {
		n = read(fd, buf, sizeof(buf));
		good = n > 0;
		for (ssize_t i = 0; good && i < n; i++) {
			good = buf[i] == pattern(done + (unsigned long)i);
		}
	}
	check(good && done == total, "create a file, write 100 KB, read it back");

	good = pwrite(fd, "0123456789", 10, 50000) == 10 && pread(fd, text, 12, 49999) == 12 &&
	    (unsigned char)text[0] == pattern(49999) && memcmp(text + 1, "0123456789", 10) == 0 &&
	    (unsigned char)text[11] == pattern(50010);
	check(good, "overwrite in the middle");

	fd2 = open("/tmp/t/file", O_WRONLY | O_APPEND, 0);
	good = fd2 >= 0 && write(fd2, "tail!", 5) == 5 && fstat(fd, &st) == 0 && st.st_size == (off_t)total + 5 &&
	    pread(fd, text, 5, (off_t)total) == 5 && memcmp(text, "tail!", 5) == 0;
	close(fd2);
	check(good, "append");

	good = ftruncate(fd, 1000) == 0 && fstat(fd, &st) == 0 && st.st_size == 1000 && ftruncate(fd, 40000) == 0 &&
	    pread(fd, buf, 2000, 0) == 2000;
	for (int i = 0; good && i < 2000; i++) {
		good = buf[i] == (i < 1000 ? pattern((unsigned long)i) : 0);
	}
	good = good && pread(fd, buf, 100, 30000) == 100 && buf[0] == 0 && buf[99] == 0 && pread(fd, buf, 10, 40000) == 0;
	check(good, "truncate, then extend: the new part reads as zeros");

	good = rename("/tmp/t/file", "/tmp/t/renamed") == 0 && stat("/tmp/t/file", &st) != 0 && errno == 2 &&
	    stat("/tmp/t/renamed", &st) == 0 && st.st_size == 40000;
	check(good, "rename");

	good = link("/tmp/t/renamed", "/tmp/t/hard") == 0 && fstat(fd, &st) == 0 && st.st_nlink == 2 &&
	    unlink("/tmp/t/renamed") == 0 && fstat(fd, &st) == 0 && st.st_nlink == 1;
	check(good, "hard link, remove the first name");

	good = unlink("/tmp/t/hard") == 0 && stat("/tmp/t/hard", &st) != 0 && fstat(fd, &st) == 0 && st.st_nlink == 0 &&
	    pread(fd, buf, 100, 0) == 100 && buf[5] == pattern(5) && pwrite(fd, "x", 1, 0) == 1;
	close(fd);
	check(good, "a removed file stays usable while it is open");

	n = symlink("some/where else", "/tmp/t/symlink") == 0 ? readlink("/tmp/t/symlink", text, sizeof(text) - 1) : -1;
	text[n > 0 ? n : 0] = 0;
	check(n == 15 && strcmp(text, "some/where else") == 0 && lstat("/tmp/t/symlink", &st) == 0 &&
	    (st.st_mode & S_IFMT) == S_IFLNK, "symbolic link");

	good = mkdir("/tmp/t/a", 0700) == 0 && mkdir("/tmp/t/a/b", 0700) == 0 && rmdir("/tmp/t/a") != 0 && errno == 66 &&
	    rename("/tmp/t/a", "/tmp/t/c") == 0 && stat("/tmp/t/c/b", &st) == 0 && stat("/tmp/t/c/b/..", &st) == 0 &&
	    rename("/tmp/t/c", "/tmp/t/c/b/inside") != 0 && rmdir("/tmp/t/c/b") == 0 && rmdir("/tmp/t/c") == 0 &&
	    stat("/tmp/t/c", &st) != 0;
	check(good, "directories: nest, refuse to remove a full one, rename, remove");

	fd = open("/tmp/t/mapped", O_RDWR | O_CREAT, 0600);
	map = fd >= 0 && ftruncate(fd, 65536) == 0 ? mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
	good = map != MAP_FAILED;
	if (good) {
		memset(map + 1000, 'M', 100);
		good = pread(fd, buf, 102, 999) == 102 && buf[0] == 0 && buf[1] == 'M' && buf[100] == 'M' && buf[101] == 0;
	}
	check(good, "shared mapping: what is stored through memory is seen by read()");
	good = good && pwrite(fd, "WWWW", 4, 40000) == 4 && map[40000] == 'W' && map[40003] == 'W' && map[1000] == 'M';
	check(good, "and what write() stores is seen through the mapping");
	if (map != MAP_FAILED) {
		munmap(map, 65536);
	}
	close(fd);

	s = socket(AF_UNIX, SOCK_STREAM, 0);
	good = s >= 0 && bind(s, &sun, sizeof(sun)) == 0 && stat(sun.sun_path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFSOCK;
	close(s);
	check(good, "bind a local socket to a name");

	good = mkdir("/tmp/t/many", 0755) == 0;
	for (int i = 0; good && i < 300; i++) {
		char name[32] = "/tmp/t/many/f000";

		name[13] = (char)('0' + i / 100), name[14] = (char)('0' + i / 10 % 10), name[15] = (char)('0' + i % 10);
		fd = open(name, O_WRONLY | O_CREAT, 0644);
		good = fd >= 0 && write(fd, name, 16) == 16;
		close(fd);
	}
	good = good && count_entries("/tmp/t/many") == 300;
	for (int i = 0; good && i < 300; i++) {
		char name[32] = "/tmp/t/many/f000";

		name[13] = (char)('0' + i / 100), name[14] = (char)('0' + i / 10 % 10), name[15] = (char)('0' + i % 10);
		good = unlink(name) == 0;
	}
	check(good && count_entries("/tmp/t/many") == 0 && rmdir("/tmp/t/many") == 0, "300 files in one directory: create, list, remove");

	list_tree("/tmp/t", 1);
}

/* Run one line of /etc/rc: words separated by blanks, no quoting; a last word "&" = do not wait. */
static void
run_command(char *line)
{
	char *argv[64];
	/* /var/jb/... first: a package manager's own programs call one another by name (dpkg, dpkg-query) */
	char *envp[] = { "PATH=/var/jb/usr/bin:/var/jb/bin:/var/jb/usr/sbin:/var/jb/sbin:/bin:/sbin:/usr/bin:/usr/sbin",
		         "HOME=/var/mobile", "TERM=dumb", NULL };
	const char *append_to = NULL;
	int argc = 0, status = 0, background = 0;
	struct stat st;
	pid_t pid;

	for (char *p = line; *p && argc < 63;) {
		while (*p == ' ' || *p == '\t') {
			*p++ = 0;
		}
		if (!*p) {
			break;
		}
		argv[argc++] = p;
		while (*p && *p != ' ' && *p != '\t') {
			p++;
		}
	}
	argv[argc] = NULL;
	if (argc == 0) {
		return;
	}

	printf("\n$");
	for (int i = 0; i < argc; i++) {
		printf(" %s", argv[i]);
	}
	printf("\n");
	if (argc > 1 && strcmp(argv[argc - 1], "&") == 0) {
		background = 1;
		argv[--argc] = NULL;
	}
	/* "... >> FILE": its output added to FILE (a list keeps results there and shows them at its end) */
	if (argc > 2 && strcmp(argv[argc - 2], ">>") == 0) {
		append_to = argv[argc - 1];
		argc -= 2;
		argv[argc] = NULL;
	}

	/* "sleep seconds": nothing for that long, without starting a program (a list's pause during a boot) */
	if (strcmp(argv[0], "sleep") == 0 && argc > 1) {
		int seconds = 0;

		for (const char *d = argv[1]; *d >= '0' && *d <= '9'; d++) {
			seconds = seconds * 10 + (*d - '0');
		}
		for (int left = seconds * 5; left > 0; left--) {
			usleep(200000);
		}
		return;
	}

	/* "exec program args": become that program, keeping process number 1 */
	if (strcmp(argv[0], "exec") == 0 && argc > 1) {
		/*
		 * With etc/quiet in our image (build.sh QUIET=1), what this program says on its
		 * standard error is dropped. It is meant for launchd, which says a few thousand lines
		 * about its own business in a couple of minutes and pushes everything else out of the
		 * kernel's log; the daemons it starts keep their own standard error on the console
		 * (mkjobs.py sets it), and so does everything the job runner runs.
		 */
		if (stat(in_image("/etc/quiet"), &st) == 0) {
			int null = open("/dev/null", O_WRONLY, 0);

			if (null >= 0) {
				dup2(null, 2);
				close(null);
			}
		}
		if (flash_root_mode && strcmp(argv[1], "/sbin/launchd.ios") == 0) {
			argv[1] = "/sbin/launchd";      /* the root is iOS's own volume: its launchd is that */
		}
		execve(argv[1], argv + 1, envp);
		printf("%s: %s\n", argv[1], strerror(errno));
		return;
	}

	pid = fork();
	if (pid == 0) {
		if (append_to != NULL) {
			int fd = open(append_to, O_WRONLY | O_CREAT | O_APPEND, 0644);

			if (fd >= 0) {
				dup2(fd, 1);
				dup2(fd, 2);
				close(fd);
			}
		}
		execve(argv[0], argv, envp);
		printf("%s: %s\n", argv[0], strerror(errno));
		_exit(127);
	}
	if (background && pid > 0) {
		return;
	}
	if (pid < 0 || wait4(pid, &status, 0, NULL) != pid) {
		printf("[could not run: %s]\n", strerror(errno));
	} else if (!WIFEXITED(status)) {
		printf("[killed by signal %d]\n", WTERMSIG(status));
	} else if (WEXITSTATUS(status) != 0) {
		printf("[exit status %d]\n", WEXITSTATUS(status));
	}
}

static void
run_rc(const char *path)
{
	/*
	 * 64 KB and not 8 KB: a generated job list is one line per case, and
	 * tools/air/intrincheck.py --emit writes 226 of them, 21 KB. At 8 KB this read the
	 * first 94 lines and the rest was not there -- no error, no short line, simply jobs
	 * that did not run, which looks exactly like a test that found nothing.
	 */
	static char script[65536];

	if (read_whole(path, script, sizeof(script)) < 0) {
		return;
	}

	printf("\n=== %s ===\n", path);
	for (char *line = script; *line;) {
		char *end = strchr(line, '\n');

		if (end) {
			*end = 0;
		}
		if (*line != '#') {
			run_command(line);
		}
		if (!end) {
			break;
		}
		line = end + 1;
	}
}

static void
test_devices(void)
{
	unsigned char buf[16];
	unsigned sum = 0;
	int fd, good;

	printf("\n-- devices --\n");
	check(list_tree("/dev", 0) > 3, "devfs is mounted on /dev");

	fd = open("/dev/zero", O_RDONLY, 0);
	memset(buf, 0xff, sizeof(buf));
	good = fd >= 0 && read(fd, buf, sizeof(buf)) == (ssize_t)sizeof(buf);
	for (unsigned i = 0; i < sizeof(buf); i++) {
		sum += buf[i];
	}
	close(fd);
	check(good && sum == 0, "/dev/zero");

	fd = open("/dev/null", O_WRONLY, 0);
	check(fd >= 0 && write(fd, "x", 1) == 1, "/dev/null");
	close(fd);

	fd = open("/dev/random", O_RDONLY, 0);
	memset(buf, 0, sizeof(buf));
	good = fd >= 0 && read(fd, buf, sizeof(buf)) == (ssize_t)sizeof(buf);
	close(fd);
	printf("  /dev/random:");
	for (unsigned i = 0; i < sizeof(buf); i++) {
		printf(" %02x", buf[i]);
		sum += buf[i];
	}
	printf("\n");
	check(good && sum != 0, "/dev/random");
}

static void
test_time(void)
{
	struct timeval before = { 0 }, after = { 0 };
	long elapsed;

	printf("\n-- time --\n");
	gettimeofday(&before, NULL);
	usleep(200000);
	gettimeofday(&after, NULL);
	elapsed = (after.tv_sec - before.tv_sec) * 1000 + (after.tv_usec - before.tv_usec) / 1000;
	printf("  slept 200 ms, the clock advanced %ld ms\n", elapsed);
	check(elapsed >= 190 && elapsed < 1000, "sleep and wall clock agree");
}

/* The number a boot argument says; FALLBACK when it is not there or is not one. */
static int
boot_number(const char *name, int fallback)
{
	const char *value = boot_arg(name);

	return value == NULL || *value < '0' || *value > '9' ? fallback : (int)parse_number(value, 10);
}

/*
 * A program started behind the boot rather than in it: a child of this process, its output into LOG (nothing
 * when LOG is NULL), and SECONDS later PROGRAM with ARGS and ENVP in its place. Process 1 goes on to become
 * launchd meanwhile, which does not wait for it either; the child is a process of its own from the fork on.
 */
static void
start_in_background(const char *program, char *const args[], char *const envp[], int seconds, const char *log)
{
	pid_t pid = fork();

	if (pid < 0) {
		printf("  %s: not started: %s\n", program, strerror(errno));
		return;
	}
	if (pid != 0) {
		printf("  %s: in the background%s\n", program, seconds > 0 ? ", a moment after this" : "");
		return;
	}
	if (log != NULL) {
		int fd = open(log, O_WRONLY | O_CREAT | O_APPEND, 0644);

		if (fd >= 0) {
			dup2(fd, 1);
			dup2(fd, 2);
			close(fd);
		}
	}
	for (int left = seconds * 5; left > 0; left--) {
		usleep(200000);
	}
	execve(program, args, envp);
	_exit(127);
}

/*
 * A library an injected program will be able to open. The name given to kern.exec_inject is the one
 * the *program* resolves, and this program's own view of the volume can differ from it: when this
 * init is not the root itself its image is mounted elsewhere (in_image()). So both are looked at,
 * and only a regular file counts -- a directory or a dangling link would make dyld fail the start of
 * the program the group names, which is worse than not inserting the library at all.
 */
static int
injected_file_there(const char *runtime_path)
{
    struct stat st;

    if (stat(runtime_path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFREG) {
        return 1;
    }
    if (strncmp(runtime_path, "/redwood/", 9) == 0 &&
        stat(in_image(runtime_path + 8), &st) == 0 && (st.st_mode & S_IFMT) == S_IFREG) {
        return 1;
    }
    return 0;
}

/*
 * One "LIBRARY NAME NAME ..." group appended to CONF (groups are separated by ";", which is what
 * kern.exec_inject splits on: bsd/kern/kern_exec.c, exec_inject_env). LENGTH is the length CONF has
 * now; the new length, or -1 when the group does not fit -- nothing is written then, because a half
 * group handed to the kernel names a program that does not exist and inserts nothing at all, with no
 * word about it. NAMES is the space-separated list the group carries.
 */
static long
inject_group(char *conf, long length, size_t size, const char *library, const char *names)
{
	size_t liblen = strlen(library), namelen = strlen(names);
	long used = (long)liblen + 1 + (long)namelen;

	if (length > 0) {
		used += 1;
	}
	if (length + used + 1 > (long)size) {
		return -1;
	}
	if (length > 0) {
		conf[length++] = ';';
	}
	memcpy(conf + length, library, liblen);
	length += (long)liblen;
	conf[length++] = ' ';
	memcpy(conf + length, names, namelen);
	length += (long)namelen;
	conf[length] = 0;
	return length;
}

/*
 * Does CONF already carry a group for LIBRARY? (A group may only be named once: two groups of the
 * same library both match a program, and dyld is then handed the same file twice.)
 */
static int
inject_group_present(const char *conf, const char *library)
{
	size_t len = strlen(library);
	const char *p = conf;

	while (*p != 0) {
		while (*p == ';' || *p == ' ') {
			p++;
		}
		if (strncmp(p, library, len) == 0 && (p[len] == ' ' || p[len] == ';' || p[len] == 0)) {
			return 1;
		}
		while (*p != 0 && *p != ';') {
			p++;
		}
	}
	return 0;
}

/* The first of CANDIDATES that is a file a program can open, or NULL. */
static const char *
injected_first_there(const char *const *candidates, int count)
{
	int i;

	for (i = 0; i < count; i++) {
		if (injected_file_there(candidates[i])) {
			return candidates[i];
		}
	}
	return NULL;
}

/*
 * The programs the signer's shim goes into when the boot names none of its own: the daemons that
 * sign an application's receipt, the App Store's own process, the widget that fetches a paid app's
 * data, the games daemon, and the activation daemon (a purchase that cannot be activated is a
 * purchase that does not install).
 */
#define MESCAL_PROGRAMS "appstored itunesstored amsaccountsd akd accountsd AppStore WeatherWidget " \
	"gamed mobileactivationd"

/*
 * The App Store's full Mescal shim, when the boot asks for the purchase path.
 *
 * etc/inject.sapd.conf names the libraries of the signer, and the image's build writes the *base*
 * Mescal shim into it: the one that answers a signature and nothing else. The purchase path (STDRDL
 * -> volumeStoreDownloadProduct, the 5002 retries, STDQ, the externalVersionId resolver, the akpu/ACL
 * keychain downgrade) is the second library, libhakios-mescal-full.dylib, and which of the two goes
 * into the daemons that sign is this program's decision, not the image's: it is the only place that
 * knows what the boot asked for and what the phone actually has.
 *
 * sapd=2 (or sapd_buy=1) -> the full shim, from the persistent volume first: it is built outside the
 * image and placed in /private/var/hakios/lib, which survives a reflash of the boot image. When it is
 * not there the image's own copy is used, and when neither is, the base shim -- a phone that signed
 * before this change keeps signing -- and the line says which of the three happened.
 *
 * The programs are the ones the file itself named for the Mescal shim (NAMES, NULL when it named
 * none): a daemon list longer than the nine below belongs to the image, not here.
 *
 * At sapd=0/1 nothing happens at all: the file's own list stands exactly as it was.
 */
static void
inject_mescal_full(char *conf, long *length, size_t size, const char *names)
{
	static const char *const full_paths[] = {
		"/private/var/hakios/lib/libhakios-mescal-full.dylib",
		"/redwood/lib/libhakios-mescal-full.dylib",
	};
	static const char *const base_paths[] = {
		"/private/var/hakios/lib/libhakios-mescal.dylib",
		"/redwood/lib/libhakios-mescal.dylib",
	};
	int sapd = boot_number("sapd", 0);
	int buy = boot_number("sapd_buy", 0);
	const char *library;
	long at;

	if (sapd < 2 && buy == 0) {
		return;
	}
	library = injected_first_there(full_paths, (int)(sizeof(full_paths) / sizeof(full_paths[0])));
	if (library == NULL) {
		library = injected_first_there(base_paths, (int)(sizeof(base_paths) / sizeof(base_paths[0])));
	}
	if (library == NULL) {
		printf("init: sapd=%d sapd_buy=%d, but neither libhakios-mescal-full.dylib nor "
		    "libhakios-mescal.dylib is in the image or on the persistent volume: nothing is "
		    "inserted for the store\n", sapd, buy);
		return;
	}
	at = inject_group(conf, *length, size, library, names != NULL ? names : MESCAL_PROGRAMS);
	if (at < 0) {
		printf("init: the Mescal group does not fit with etc/inject.conf: not inserted\n");
		return;
	}
	*length = at;
	printf("init: the store's shim is %s (sapd=%d sapd_buy=%d)\n", library, sapd, buy);
}

/*
 * appleid_compat=1 (default 0): the Apple ID and activation compatibility libraries, when the image
 * has them. out/compat of the f11 port builds them; they answer for a different thing than the
 * signer's list does (a keychain write with no enclave, the bag key, the MobileGestalt fuse
 * answers), and both libraries refuse every call unless that same argument is on, so a boot without
 * it is exactly the boot before this code.
 *
 * libhakios-activation.dylib interposes MGCopyAnswer by address, and so does libhakios-mad.dylib,
 * which etc/inject.sapd.conf injects into the same daemon: when the latter is already named for
 * mobileactivationd, the activation library is not added on top of it ("inject one of the two, not
 * both", its README).
 */
static void
inject_appleid_compat(char *conf, long *length, size_t size)
{
	static const char *const appleid_paths[] = {
		"/private/var/hakios/lib/libhakios-appleid.dylib",
		"/redwood/lib/libhakios-appleid.dylib",
	};
	static const char *const activation_paths[] = {
		"/private/var/hakios/lib/libhakios-activation.dylib",
		"/redwood/lib/libhakios-activation.dylib",
	};
	const char *library;
	long at;

	/* n03_f38_appleid_dedup */
	vayu_f38_store_policy_t f38 = init_f38_store_policy();
	int compat_on = boot_number("appleid_compat", 0) != 0 ||
	    (f38.dedup && boot_arg("appleid_compat") == NULL);
	if (!compat_on) {
		return;
	}
	library = injected_first_there(appleid_paths, (int)(sizeof(appleid_paths) / sizeof(appleid_paths[0])));
	if (library != NULL) {
		if (f38.dedup && (inject_group_present(conf, "/redwood/lib/libhakios-appleid.dylib") ||
		    inject_group_present(conf, "/private/var/hakios/lib/libhakios-appleid.dylib"))) {
			printf("init: f38-dedup: %s already present in inject table (skipping duplicate)\n", library);
		} else {
			at = inject_group(conf, *length, size, library, "akd accountsd appstored itunesstored "
			    "amsaccountsd AppStore");
			if (at < 0) {
				printf("init: the Apple ID group does not fit with etc/inject.conf: not inserted\n");
			} else {
				*length = at;
				printf("init: the Apple ID compatibility library is %s\n", library);
			}
		}
	} else {
		printf("init: appleid_compat=1, but there is no libhakios-appleid.dylib to insert\n");
	}
	library = injected_first_there(activation_paths,
	    (int)(sizeof(activation_paths) / sizeof(activation_paths[0])));
	if (library == NULL) {
		printf("init: appleid_compat=1, but there is no libhakios-activation.dylib to insert\n");
		return;
	}
	if (f38.dedup ? (vayu_inject_group_targets_prog(conf, "/redwood/lib/libhakios-mad.dylib", "mobileactivationd") ||
	    vayu_inject_group_targets_prog(conf, "/private/var/hakios/lib/libhakios-mad.dylib", "mobileactivationd")) :
	    (inject_group_present(conf, "/redwood/lib/libhakios-mad.dylib") ||
	    inject_group_present(conf, "/private/var/hakios/lib/libhakios-mad.dylib"))) {
		printf("init: %s not inserted into mobileactivationd: libhakios-mad.dylib is already "
		    "there and interposes the same call\n", library);
		return;
	}
	at = inject_group(conf, *length, size, library, "mobileactivationd");
	if (at < 0) {
		printf("init: the activation group does not fit with etc/inject.conf: not inserted\n");
	} else {
		*length = at;
		printf("init: the activation compatibility library is %s\n", library);
	}
}

/*
 * A line of etc/inject.sapd.conf that names the Mescal shim, whichever of the two it is: those lines
 * are dropped from the file's list because inject_mescal_full() above is what decides which of the
 * two goes into the daemons, and because a library named in two groups reaches dyld twice.
 */
static int
sapd_line_is_mescal(const char *line, long length)
{
	static const char *const prefixes[] = {
		"/redwood/lib/libhakios-mescal",
		"/private/var/hakios/lib/libhakios-mescal",
	};
	unsigned k;

	for (k = 0; k < sizeof(prefixes) / sizeof(prefixes[0]); k++) {
		size_t len = strlen(prefixes[k]);

		if ((size_t)length >= len && strncmp(line, prefixes[k], len) == 0) {
			return 1;
		}
	}
	return 0;
}

/*
 * etc/inject.conf is one line, "LIBRARY NAME NAME ...": the kernel starts the programs with
 * these file names with the library inserted (sysctl kern.exec_inject, see libhakios).
 */
static void
configure_inject(void)
{
	/*
	 * 4 KB and not 512 bytes: the file was already 267 bytes with three insertions in it,
	 * half the buffer, and what overflowing it does is the worst of the three places this
	 * pattern was in. The tail is not dropped -- it is handed to kern.exec_inject as half a
	 * program name, which then matches nothing, so the insertion simply never happens and
	 * nothing says why.
	 */
	char conf[4096];
	long n = (long)read_whole(in_image("/etc/inject.conf"), conf, sizeof(conf));

	if (n < 0) {
		return;
	}
	while (n > 0 && (conf[n - 1] == '\n' || conf[n - 1] == ' ')) {
		n--;
	}
	if (n <= 0) {
		return;
	}
	conf[n] = 0;
	/* one "LIBRARY NAME..." per line in the file; the kernel wants them separated by ";" */
	for (long i = 0; i < n; i++) {
		if (conf[i] == '\n') {
			conf[i] = ';';
		}
	}
	/*
	 * sapd=1 (default 0): and the libraries that speak to the on-device signer (etc/inject.sapd.conf, written by
	 * build.sh: libhakios-mescal, libhakios-store, libhakios-fairplay, libhakios-mad). Appended here rather than
	 * put in etc/inject.conf at build time, so that a phone booted without sapd=1 asks its daemons for nothing
	 * of it -- the injection is what makes an application sign through it.
	 *
	 * The file's Mescal lines are dropped on the way in: which of the two Mescal shims the daemons get is
	 * decided below (inject_mescal_full), on what the boot asked for and what the phone actually has, and a
	 * library named in two groups would reach dyld twice.
	 */
	if (boot_number("sapd", 0) != 0) {
		char extra[2048], wanted[2048], mescal[1024];
		long m = (long)read_whole(in_image("/etc/inject.sapd.conf"), extra, sizeof(extra));
		int have_mescal = 0;

		mescal[0] = 0;
		if (m > 0) {
			long at = n, k = 0, start = 0;

			for (long i = 0; i <= m; i++) {
				long first, len;

				if (i < m && extra[i] != '\n') {
					continue;
				}
				first = start;
				len = i - start;
				start = i + 1;
				while (len > 0 && (extra[first] == ' ' || extra[first] == '\t')) {
					first++;
					len--;
				}
				while (len > 0 && (extra[first + len - 1] == ' ' || extra[first + len - 1] == '\t' ||
				    extra[first + len - 1] == '\r')) {
					len--;
				}
				if (len == 0) {
					continue;
				}
				if (sapd_line_is_mescal(extra + first, len)) {
					/* its programs are kept, its library is inject_mescal_full()'s */
					long space = 0;

					if (!have_mescal) {
						while (space < len && extra[first + space] != ' ') {
							space++;
						}
						while (space < len && extra[first + space] == ' ') {
							space++;
						}
						if (space < len && len - space < (long)sizeof(mescal)) {
							memcpy(mescal, extra + first + space, (size_t)(len - space));
							mescal[len - space] = 0;
							have_mescal = 1;
						}
					}
					continue;
				}
				if (k + len + 1 >= (long)sizeof(wanted)) {
					printf("init: etc/inject.sapd.conf does not fit in %ld bytes: the rest of "
					    "it is not used\n", (long)sizeof(wanted) - 1);
					break;
				}
				memcpy(wanted + k, extra + first, (size_t)len);
				k += len;
				wanted[k++] = '\n';
			}
			while (k > 0 && wanted[k - 1] == '\n') {
				k--;
			}
			for (long i = 0; i < k; i++) {
				if (wanted[i] == '\n') {
					wanted[i] = ';';
				}
			}
			wanted[k] = 0;
			if (k > 0 && at > 0 && at + 1 + k < (long)sizeof(conf)) {
				conf[at++] = ';';
				memcpy(conf + at, wanted, (size_t)k);
				at += k;
				conf[at] = 0;
				n = at;
				printf("init: library insertion for sapd: %s\n", wanted);
			} else if (k > 0) {
				printf("init: etc/inject.sapd.conf does not fit with etc/inject.conf: not inserted\n");
			}
		} else {
			printf("init: sapd=1, but there is no etc/inject.sapd.conf: nothing is inserted for it\n");
		}
		/* the shim that can buy (sapd=2, or sapd_buy=1) */
		inject_mescal_full(conf, &n, sizeof(conf), have_mescal ? mescal : NULL);
	}
	/*
	 * appleid_compat=1 answers for the Apple ID and not for the signer, so it has its own argument and
	 * its own place: a boot that wants the keychain's writes to work without an enclave asks for it
	 * whether or not it also runs the signer.
	 */
	inject_appleid_compat(conf, &n, sizeof(conf));
	/* F42_09_INIT_RUCA_MODE_LOG: log exact vayu_ruca_scoped mode (1=RU-TLD, 2=strict RU services) */
	{
		long ruca_mode = boot_number("vayu_ruca_scoped", 0);
		if (ruca_mode != 0) {
			static const char ruca_group[] =
			    ";/redwood/lib/libhakios.ruca.dylib MobileSafari SafariViewService com.apple.WebKit.Networking nsurlsessiond Sileo ruca_selftest @apps";
			size_t rlen = sizeof(ruca_group) - 1;
			if (n > 0 && (size_t)n + rlen < sizeof(conf)) {
				memcpy(conf + n, ruca_group, rlen);
				n += (long)rlen;
				conf[n] = 0;
				printf("init: domain-scoped Russian CA enabled (vayu_ruca_scoped=%ld)\n", ruca_mode);
			}
		}
	}
	/* vayu_m04_replay_inject: inject libhakios-replay.dylib into ReplayKit/media daemons */
	if ((boot_number("vayu_f39", 0) != 0 || boot_number("vayu_replay_enc", 0) != 0) &&
	    vayu_i16_strstr(conf, "libhakios-replay.dylib") == NULL) {
		const char *rgroup = NULL;
		struct stat rst;
		if (stat("/private/var/hakios/lib/libhakios-replay.dylib", &rst) == 0) {
			rgroup = ";/private/var/hakios/lib/libhakios-replay.dylib replayd mediaserverd ReplayKitAngel vayu_screenrec";
		} else if (stat("/redwood/lib/libhakios-replay.dylib", &rst) == 0) {
			rgroup = ";/redwood/lib/libhakios-replay.dylib replayd mediaserverd ReplayKitAngel vayu_screenrec";
		}
		if (rgroup != NULL) {
			size_t rlen = strlen(rgroup);
			if (n > 0 && (size_t)n + rlen < sizeof(conf)) {
				memcpy(conf + n, rgroup, rlen);
				n += (long)rlen;
				conf[n] = 0;
				printf("init: ReplayKit SW HEVC injection armed (%s)\n", rgroup + 1);
			}
		} else {
			printf("init: vayu_replay_enc/vayu_f39 set, but libhakios-replay.dylib not found\n");
		}
	}
	/* n03_f38_configure_inject_dedup */
	{
		vayu_f38_store_policy_t f38 = init_f38_store_policy();
		if (f38.dedup) {
			int sapd_on = boot_number("sapd", 0) != 0;
			int fp_diag = boot_number("vayu_fairplay_trace", 0) != 0 ||
			    boot_number("vayu_fairplay_env", 0) != 0;
			int have_sapd_fp = inject_group_present(conf, "/redwood/lib/libhakios-fairplay.dylib") ||
			    inject_group_present(conf, "/private/var/hakios/lib/libhakios-fairplay.dylib");
			if (sapd_on && have_sapd_fp && !fp_diag) {
				if (vayu_inject_strip_library(conf, "/redwood/lib/libhakios.fairplay.dylib") > 0) {
					printf("init: f38-dedup: stripped conflicting /redwood/lib/libhakios.fairplay.dylib\n");
				}
				(void)vayu_inject_replace_targets(conf, sizeof(conf),
				    "/redwood/lib/libhakios-fairplay.dylib", "fairplayd.H2");
				(void)vayu_inject_replace_targets(conf, sizeof(conf),
				    "/private/var/hakios/lib/libhakios-fairplay.dylib", "fairplayd.H2");
			}
			{
				int dropped = vayu_inject_dedup_groups(conf);
				if (dropped > 0) {
					printf("init: f38-dedup: removed %d duplicate inject group(s)\n", dropped);
				}
			}
			(void)vayu_inject_ensure_prog_in_group(conf, sizeof(conf),
			    "/redwood/lib/libhakios-mescal-full.dylib", "weatherd");
			(void)vayu_inject_ensure_prog_in_group(conf, sizeof(conf),
			    "/private/var/hakios/lib/libhakios-mescal-full.dylib", "weatherd");
			(void)vayu_inject_ensure_prog_in_group(conf, sizeof(conf),
			    "/redwood/lib/libhakios-mescal-full.dylib", "mobileactivationd");
			(void)vayu_inject_ensure_prog_in_group(conf, sizeof(conf),
			    "/private/var/hakios/lib/libhakios-mescal-full.dylib", "mobileactivationd");
			n = (long)strlen(conf);
		}
	}
	if (sysctlbyname("kern.exec_inject", NULL, NULL, conf, (size_t)n + 1) == 0) {
		printf("init: library insertion: %s\n", conf);
	} else {
		printf("init: kern.exec_inject: error %d\n", errno);
	}
}

/*
 * 64 hex digits, one line, nothing else: the format bsd/dev/vayu_wifi_rsn.c reads the network's PMK
 * in. True when TEXT is exactly that (a trailing newline or CR is allowed). The value is never
 * printed: the answer is what says whether the file may be used at all.
 */
static int
pmk_hex_ok(const char *text, size_t length)
{
	size_t len = length;

	while (len > 0 && (text[len - 1] == '\n' || text[len - 1] == '\r' || text[len - 1] == ' ')) {
		len--;
	}
	if (len != 64) {
		return 0;
	}
	for (size_t i = 0; i < len; i++) {
		char c = text[i];

		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
			return 0;
		}
	}
	return 1;
}

/*
 * vayu_wifi_var_persist=1 (default 0): the key of the Wi-Fi network this phone joins lives on the
 * persistent volume instead of in the boot image.
 *
 * bsd/dev/vayu_wifi_rsn.c reads a network's PMK from /redwood/etc/vayu-wifi/wifi.pmk (64 hex digits,
 * one line), which the image build copies out of the owner's own tree (build.sh: ../fw-wifi/wifi.pmk,
 * left out with SHARE=1). That path is inside the image, so a key in it comes back with every
 * reflash and is in every copy of the image. The same 64 digits can live in
 * /private/var/hakios/wifi/wifi.pmk instead: on the flash, written by Settings or by the owner, never
 * by this program and never by an image. bsd/dev/vayu_wifi_sta.c reads that file under the same boot
 * argument, and refuses it unless it is a regular file only its owner can read.
 *
 * This is the half that needs a filesystem: the directory, and the mode. Nothing is copied: a key
 * that is already in the image stays where its owner put it, and the line below only says so.
 */
static void
wifi_pmk_prepare(void)
{
	static const char *const dir = "/private/var/hakios/wifi";
	static const char *const var_file = "/private/var/hakios/wifi/wifi.pmk";
	struct stat st;
	int level;

	level = boot_number("vayu_wifi_var_persist", 0);
	if (level == 0) {
		return;
	}
	printf("\n-- the Wi-Fi key on the persistent volume (vayu_wifi_var_persist=%d) --\n", level);
	if (stat(dir, &st) != 0 || (st.st_mode & S_IFMT) != S_IFDIR) {
		if (mkdir(dir, 0700) != 0) {
			printf("  %s: %s (nothing is read from it)\n", dir, strerror(errno));
			return;
		}
		(void)chmod(dir, 0700);
		printf("  %s: made, 0700\n", dir);
	}
	if (stat(var_file, &st) == 0 && (st.st_mode & S_IFMT) == S_IFREG) {
		char text[192];
		ssize_t got;
		unsigned was = (unsigned)(st.st_mode & 0777);

		if ((st.st_mode & 077) != 0) {
			if (chmod(var_file, 0600) != 0) {
				printf("  %s: %03o, and it cannot be made 0600 (%s): the kernel will not use "
				    "it\n", var_file, was, strerror(errno));
				return;
			}
			printf("  %s: made 0600 (was %03o)\n", var_file, was);
		}
		got = read_whole(var_file, text, sizeof(text));
		if (got < 0) {
			printf("  %s: %s\n", var_file, strerror(errno));
		} else if (!pmk_hex_ok(text, (size_t)got)) {
			printf("  %s: %ld bytes, not 64 hex digits on one line: the kernel will not use it\n",
			    var_file, (long)got);
		} else {
			printf("  %s: 64 hex digits, 0600: the network's key (not printed)\n", var_file);
		}
		memset(text, 0, sizeof(text));
	} else {
		printf("  %s: not there; Settings, or the owner, writes it\n", var_file);
	}
	if (stat(in_image("/etc/vayu-wifi/wifi.pmk"), &st) == 0) {
		printf("  the image carries a key of its own (/etc/vayu-wifi/wifi.pmk): a boot with "
		    "vayu_wifi_pmk_file=1 still reads that one, and it comes back with the image\n");
	}
}

/*
 * jb_prep=1 (default 0): the package manager's prefix, ready for use at every boot.
 *
 * /private/var/jb is grafted anew at every boot (mount_writable), and three things are made anew with it:
 * Sileo's giveMeRoot comes back without its setuid bit (it is run as root's helper and Sileo reads back the
 * byte it writes, so a copy that came back 0755 answers "unable to get root" and nothing installs); apt's and
 * Sileo's own directories come back root's instead of mobile's (a package is downloaded as mobile and its
 * index read as root); and /Applications, which the last boot's uicache filled, can be left holding a link to
 * an application the prefix no longer has -- launchd's access(/Applications/Filza, X_OK) on it failed with
 * errno 2 for the whole run, and Filza was dead in the UI with nothing missing on the flash.
 *
 * Then the prefix's own preparation, /var/jb/prep.sh, in the background: the firmware step, the repairs, and
 * uicache -p for Sileo and Filza. Started here as well as by the boot's job list, so that a run whose job list
 * does not have the line still comes up with both applications, and in a child so that the boot does not wait
 * for it. jb_prep_delay=SECS (10 when not given) is how long that child waits for launchd's first jobs.
 */
static void
jb_prep_start(void)
{
	static const char *const helpers[] = {
		"/private/var/jb/Applications/Sileo.app/giveMeRoot",
		"/private/var/jb/usr/bin/giveMeRoot",
		"/private/var/jb/usr/libexec/giveMeRoot",
	};
	static const char *const mobiles[] = {
		"/private/var/jb/var/mobile",
		"/private/var/jb/var/lib/apt/sileolists",
		"/private/var/jb/var/lib/apt/sileolists/partial",
		"/private/var/jb/var/lib/dpkg",
		"/private/var/jb/var/log/apt",
	};
	const char *link = "/Applications/Filza";
	char target[512];
	struct stat st;
	ssize_t n;
	int found = 0, seconds;

	if (boot_number("jb_prep", 0) == 0) {
		return;
	}
	printf("\n-- the package manager's prefix, prepared (jb_prep=%d) --\n", boot_number("jb_prep", 0));
	if (stat("/private/var/jb", &st) != 0 || (st.st_mode & S_IFMT) != S_IFDIR) {
		printf("  no /private/var/jb in this run: nothing to prepare\n");
		return;
	}
	for (unsigned i = 0; i < sizeof(helpers) / sizeof(helpers[0]); i++) {
		if (lstat(helpers[i], &st) != 0 || (st.st_mode & S_IFMT) != S_IFREG) {
			continue;
		}
		found++;
		if (chown(helpers[i], 0, 0) != 0 || chmod(helpers[i], 04755) != 0) {
			printf("  %s: %s\n", helpers[i], strerror(errno));
		} else {
			printf("  %s: 4755, root's\n", helpers[i]);
		}
	}
	if (found == 0) {
		printf("  giveMeRoot: not in the prefix (Sileo installs nothing as root without it)\n");
	}
	for (unsigned i = 0; i < sizeof(mobiles) / sizeof(mobiles[0]); i++) {
		if (stat(mobiles[i], &st) == 0 && chown(mobiles[i], 501, 501) != 0) {
			printf("  %s: %s\n", mobiles[i], strerror(errno));
		}
	}
	printf("  mobile's own directories in the prefix: 501:501\n");
	/* a link to an application the prefix does not have is worse than no link at all */
	if (lstat(link, &st) == 0 && (st.st_mode & S_IFMT) == S_IFLNK) {
		n = readlink(link, target, sizeof(target) - 1);
		target[n > 0 ? (size_t)n : 0] = 0;
		if (n <= 0 || stat(target, &st) != 0) {
			printf("  %s -> %s: %s (the link goes)\n", link, n > 0 ? target : "?", strerror(errno));
			(void)unlink(link);
		} else {
			printf("  %s -> %s: there\n", link, target);
		}
	}
	/* Mount a writable ramfs (without MNT_NOSUID) at /private/preboot/jb-rw so prep.sh can
	 * stage rootless .app bundles under /private/preboot where LaunchServices registers them. */
	if (stat("/private/preboot/jb-rw", &st) != 0) {
		(void)synthetic_dir("/private/preboot/jb-rw");
	}
	if (stat("/private/preboot/jb-rw", &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR) {
		if (mount("ramfs", "/private/preboot/jb-rw", 0, NULL) == 0) {
			(void)chmod("/private/preboot/jb-rw", 0755);
			printf("  /private/preboot/jb-rw: ramfs mounted for rootless app registration\n");
			/* Stage /private/var/jb/Applications/*.app as real files on ramfs under /private/preboot/jb-rw/Applications
			 * (iOS 16.5 lsd accepts /private/preboot on persistent-id ramfs, whereas it rejects /private/var). */
			(void)mkdir("/private/preboot/jb-rw/Applications", 0755);
			(void)chmod("/private/preboot/jb-rw/Applications", 0755);
			char dbuf[8192], aname[256], afrom[512], adst[512];
			off_t dpos = 0;
			ssize_t dn;
			int dfd = open("/private/var/jb/Applications", O_RDONLY | O_DIRECTORY, 0);
			int staged = 0;
			while (dfd >= 0 && (dn = getdirentries(dfd, dbuf, sizeof(dbuf), &dpos)) > 0) {
				for (char *dp = dbuf; dp < dbuf + dn;) {
					struct dirent *de = (struct dirent *)(void *)dp;
					size_t dlen = de->d_namlen;
					if (de->d_reclen == 0) break;
					dp += de->d_reclen;
					if (dlen < 5 || dlen >= sizeof(aname) || strncmp(de->d_name + dlen - 4, ".app", 4) != 0) continue;
					memcpy(aname, de->d_name, dlen);
					aname[dlen] = 0;
					strcpy(afrom, join("/private/var/jb/Applications/", aname, ""));
					strcpy(adst, join("/private/preboot/jb-rw/Applications/", aname, ""));
					int copied = 0;
					if (copy_tree(afrom, adst, &copied)) {
						staged++;
						printf("  jb stage %s -> %s: OK (%d files)\n", afrom, adst, copied);
					} else {
						printf("  jb stage %s -> %s: FAILED\n", afrom, adst);
					}
				}
			}
			if (dfd >= 0) close(dfd);
			/* copy_file() runs chmod before chown, which clears setuid; restore 4755 root:wheel on staged giveMeRoot. */
			const char *gmr = "/private/preboot/jb-rw/Applications/Sileo.app/giveMeRoot";
			if (lstat(gmr, &st) == 0 && (st.st_mode & S_IFMT) == S_IFREG) {
				if (chown(gmr, 0, 0) == 0 && chmod(gmr, 04755) == 0) {
					printf("  staged %s: 4755, root's\n", gmr);
				}
			}
			printf("  jb applications staged in /private/preboot/jb-rw/Applications: %d\n", staged);
		}
	}
	if (stat("/var/jb/bin/sh", &st) != 0 || stat("/var/jb/prep.sh", &st) != 0) {
		printf("  /var/jb/prep.sh: %s (the prefix has no script to run)\n", strerror(errno));
		return;
	}
	{
		char *args[] = { "/var/jb/bin/sh", "/var/jb/prep.sh", NULL };
		char *envp[] = { "PATH=/var/jb/usr/bin:/var/jb/bin:/var/jb/usr/sbin:/var/jb/sbin:/bin:/sbin:/usr/bin:/usr/sbin",
		                 "HOME=/var/mobile", "TERM=dumb", NULL };

		seconds = boot_number("jb_prep_delay", 10);
		if (seconds < 0) {
			seconds = 0;
		}
		if (seconds > 300) {
			seconds = 300;
		}
		start_in_background("/var/jb/bin/sh", args, envp, seconds, NULL);
	}
}

/*
 * sapd=1 (default 0): the on-device SAP/Mescal signer, /hakios/bin/sapd -- the arm64 build of ipatool's SAP
 * engine (tools/sapd) and the four CoreFP files it signs with, /hakios/share/sapd/apple-assets-v2. build.sh puts
 * both there when it is given F11_SAPD and F11_COMPONENTS; with them in the image and the four libraries of
 * etc/inject.sapd.conf inserted (configure_inject above), an application's request is signed on the phone and
 * the App Store's pages load with no computer in the middle.
 *
 * It is started behind the boot, sapd_delay=SECS (20) after it (the phone's own Wi-Fi is up about then and sapd
 * talks to Apple for its SAP setup), its output into /private/var/log/sapd.log.
 */
static void
sapd_start(void)
{
	const char *bin = in_image("/bin/sapd");
	const char *share = in_image("/share/sapd");
	const char *assets = in_image("/share/sapd/apple-assets-v2");
	char home_env[256];
	struct stat st;
	int seconds;

	if (boot_number("sapd", 0) == 0) {
		return;
	}
	printf("\n-- the on-device signer (sapd=%d) --\n", boot_number("sapd", 0));
	if (stat(bin, &st) != 0 || (st.st_mode & S_IFMT) != S_IFREG) {
		bin = "/hakios/bin/sapd";
		share = "/hakios/share/sapd";
		assets = "/hakios/share/sapd/apple-assets-v2";
	}
	if (stat(bin, &st) != 0 || (st.st_mode & S_IFMT) != S_IFREG) {
		bin = "/private/var/hakios/bin/sapd";
		share = "/private/var/hakios/share/sapd";
		assets = "/private/var/hakios/share/sapd/apple-assets-v2";
	}
	if (stat(bin, &st) != 0 || (st.st_mode & S_IFMT) != S_IFREG) {
		printf("  %s: %s (F11_SAPD at build time puts it there)\n", bin, strerror(errno));
		return;
	}
	if (stat(assets, &st) != 0) {
		printf("  %s: %s (the four CoreFP files, F11_SAPD too)\n", assets, strerror(errno));
	}
	/* n03_f38_sapd_home_fix */
	static char sapd_home_env[256];
	vayu_f38_store_policy_t f38 = init_f38_store_policy();
	const char *use_home = share;
	if (f38.sapd_home_fix) {
		static const char *const dirs[] = {
			"/private/var/sapd-home",
			"/private/var/sapd-home/Library",
			"/private/var/sapd-home/Library/Caches",
			"/private/var/sapd-home/Library/Caches/ipatool",
			"/private/var/sapd-home/Library/Caches/ipatool/sap",
			"/private/var/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2",
		};
		static const char *const files[] = { "CommerceCore", "CommerceKit", "CoreFP", "CoreFP.icxs" };
		unsigned linked = 0;
		for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
			(void)mkdir(dirs[i], 0755);
		}
		for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
			const char *dst = join(dirs[5], "/", files[i]);
			char dst_copy[512];
			const char *src1;
			if (strlen(dst) >= sizeof(dst_copy)) continue;
			strcpy(dst_copy, dst);
			if (stat(dst_copy, &st) == 0) { linked++; continue; }
			src1 = join(assets, "/", files[i]);
			if (stat(src1, &st) == 0 && symlink(src1, dst_copy) == 0) {
				linked++;
			} else {
				const char *src2 = join(share, "/", files[i]);
				if (stat(src2, &st) == 0 && symlink(src2, dst_copy) == 0) {
					linked++;
				}
			}
		}
		use_home = "/private/var/sapd-home";
		printf("  f38-sapd-home: %u/4 SAP assets linked in %s/Library/Caches/ipatool/sap/apple-assets-v2\n",
		    linked, use_home);
	}
	{
		size_t slen = strlen(use_home);
		if (5 + slen >= sizeof(home_env)) { slen = sizeof(home_env) - 6; }
		memcpy(home_env, "HOME=", 5);
		memcpy(home_env + 5, use_home, slen);
		home_env[5 + slen] = 0;
		if (10 + slen < sizeof(sapd_home_env)) {
			memcpy(sapd_home_env, "SAPD_HOME=", 10);
			memcpy(sapd_home_env + 10, use_home, slen);
			sapd_home_env[10 + slen] = 0;
		}
	}
	{
		char *args[] = { (char *)bin, NULL };
		char *envp[5];
		int ei = 0;
		envp[ei++] = home_env;
		if (f38.sapd_home_fix) {
			envp[ei++] = sapd_home_env;
			envp[ei++] = "VAYU_SAPD_MEMLIMIT_MB=256";
		}
		envp[ei++] = "PATH=/private/var/hakios/bin:/redwood/bin:/hakios/bin:/usr/bin:/bin";
		envp[ei] = NULL;

		seconds = boot_number("sapd_delay", 20);
		if (seconds < 0) {
			seconds = 0;
		}
		if (seconds > 300) {
			seconds = 300;
		}
		start_in_background(bin, args, envp, seconds, "/private/var/log/sapd.log");
	}
}

/*
 * The kernel is configured for a very small machine (the size class "xsmall" of
 * config/MASTER.arm64.bcm2837) and so stops at 1024 vnodes, whatever the memory. An iOS system
 * with an application open needs more: the table fills ("vnode: table is full"), opens wait and
 * idle daemons are killed to free vnodes. Give it what the kernel's own rule gives a bigger
 * configuration -- one for every 64 KB of memory, and 1024 -- up to MAX_VNODES.
 */
#define MAX_VNODES      32768

static void
configure_vnodes(void)
{
	unsigned long long memsize = 0;
	size_t len = sizeof(memsize);
	int vnodes;

	if (sysctlbyname("hw.memsize", &memsize, &len, NULL, 0) != 0) {
		return;
	}
	vnodes = memsize / 65536 + 1024 > MAX_VNODES ? MAX_VNODES : (int)(memsize / 65536) + 1024;
	if (sysctlbyname("kern.maxvnodes", NULL, NULL, &vnodes, sizeof(vnodes)) == 0) {
		printf("init: up to %d vnodes\n", vnodes);
	} else {
		printf("init: kern.maxvnodes: error %d\n", errno);
	}
}

/*
 * How much memory processes may lock (vm.global_user_wire_limit, and per process vm.user_wire_limit).
 * XNU sets it at boot to a share of the RAM, as if the kernel's own wired memory were small; here the
 * RAM disks, /private/var's memory filesystem and the GPU's surfaces stay wired too. Past the limit
 * every mlock fails, and the audio server needs one each time a sound starts (its I/O buffer:
 * HALB_IOBufferManager "failed to lock the buffer", then "Unable to start IO"), so sound and haptics
 * stopped for good after a while on raphael (adelholzener69/raphael 3233e8371: all of the RAM but the
 * last 96 MB, 0 failures in 58 starts). The limits are said at every boot; boot-arg wire_limit=1 raises
 * them to all but 96 MB, wire_limit=N to all but N MB, before any daemon starts.
 */
static void
configure_wire_limit(void)
{
	unsigned long long memsize = 0, global = 0, task = 0, limit, reserve = 96;
	const char *asked = boot_arg("wire_limit");
	size_t len = sizeof(memsize);

	if (sysctlbyname("hw.memsize", &memsize, &len, NULL, 0) != 0 ||
	    (len = sizeof(global), sysctlbyname("vm.global_user_wire_limit", &global, &len, NULL, 0)) != 0 ||
	    (len = sizeof(task), sysctlbyname("vm.user_wire_limit", &task, &len, NULL, 0)) != 0) {
		printf("init: the wired-memory limits cannot be read: error %d\n", errno);
		return;
	}
	printf("init: processes may lock %llu MB in all, %llu MB each, of %llu MB\n", global >> 20, task >> 20, memsize >> 20);
	if (asked == NULL || strcmp(asked, "0") == 0) {
		return;
	}
	if (parse_number(asked, 10) > 1) {
		reserve = (unsigned long long)parse_number(asked, 10);
	}
	if (memsize <= (reserve + 256) << 20) {
		printf("init: wire_limit=%s: %llu MB of RAM leaves too little: the limits stay\n", asked, memsize >> 20);
		return;
	}
	limit = memsize - (reserve << 20);
	if (global >= limit && task >= limit) {
		return;
	}
	if (sysctlbyname("vm.global_user_wire_limit", NULL, NULL, &limit, sizeof(limit)) != 0 ||
	    sysctlbyname("vm.user_wire_limit", NULL, NULL, &limit, sizeof(limit)) != 0) {
		printf("init: wire_limit=%s: the limits cannot be set: error %d\n", asked, errno);
	}
	len = sizeof(global), (void)sysctlbyname("vm.global_user_wire_limit", &global, &len, NULL, 0);
	len = sizeof(task), (void)sysctlbyname("vm.user_wire_limit", &task, &len, NULL, 0);
	printf("init: wire_limit=%s: now %llu MB in all, %llu MB each (all but %llu MB)\n", asked, global >> 20, task >> 20,
	    reserve);
}

/*
 * The audio server's plug-in directory of the system image as it is on the root: the prebuilt images
 * (system-ru4 to ru10) were made before the rename to hakios and hold one link,
 *   RedwoodAudio.driver -> /redwood/lib/RedwoodAudio.driver,
 * while this image has the bundle as /redwood/lib/HakiosAudio.driver (src/audio_plugin.c). The link
 * dangles, mediaserverd loads no output device, iOS finds no audio route and nothing plays: TEST7 had
 * AVAudioSession "outputs [(no outputs)]", the kernel's feeder "iOS wrote 0 frames (peak 0)" for the
 * whole run, and AVPlayer waiting at t=0 with its item still AVPlayerItemStatusUnknown -- no error,
 * because nothing failed, there was nowhere to play to. (TEST3, the same system image with a boot
 * image from before the rename, played: 148237 frames, peak 3617.)
 *
 * So our directory goes in place of the image's, as it does for the iOS volume on the flash (flash_root:
 * "our audio device, not Apple's"). The name the image was built with stops mattering, and a system
 * image from either side of the rename is served.
 */
static void
bind_audio_plugins(void)
{
	struct stat st, executable;

	if (stat("/System/Library/Audio/Plug-Ins/HAL", &st) != 0) {
		printf("  no /System/Library/Audio/Plug-Ins/HAL for our audio device: %s\n", strerror(errno));
		return;
	}
	/* A bundle whose executable is missing is a plug-in the server cannot load, and it says nothing
	 * about it (TEST7): say it here, where it is a build fault and not a mystery. */
	if (stat(in_image("/hal/HakiosAudio.driver/HakiosAudio"), &executable) != 0) {
		printf("  our audio device has no executable: %s: %s\n",
		    in_image("/hal/HakiosAudio.driver/HakiosAudio"), strerror(errno));
	}
	check(bind_dir(in_image("/hal"), "/System/Library/Audio/Plug-Ins/HAL"),
	    "our audio device, not the system image's plug-ins");
}

/* ---- the home screen's icons: launchd's disabled list, and the folder of the icon cache ---- */

#define ICONS_LABEL     "com.apple.iconservices.iconservicesagent"
#define ICONS_DISABLED  "/private/var/db/com.apple.xpc.launchd/disabled.plist"
#define ICONS_CONTAINER "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.lsd.iconscache"
#define ICONS_CACHES    ICONS_CONTAINER "/Library/Caches"
#define ICONS_STORE     ICONS_CACHES "/com.apple.IconsCache"
#define ICONS_UID       276             /* _iconservices, the user its job runs as (/etc/passwd) */
#define ICONS_MOBILE    501

/*
 * The icons of the home screen, and the two ways they went away on f15u.
 *
 * SpringBoard, lsd and Spotlight ask the bootstrap server for one Mach service and then ask that
 * daemon for the pictures: com.apple.iconservices, which the job
 * com.apple.iconservices.iconservicesagent registers (MachServices in its plist, RunAtLoad false:
 * launchd makes the service stub and starts the program at the first lookup). That job was in
 * launchd's own list of disabled jobs, /private/var/db/com.apple.xpc.launchd/disabled.plist, so no
 * service was registered at all and every lookup answered the same way:
 *
 *     SpringBoard[21], lsd[65], Spotlight[481]: com.apple.iconservices: error = 3: No such process
 *
 * The list is in /private/var, which here is on the flash (var_hfs=1, /dev/ufs_var): a launchctl
 * disable from one boot of one build of this port is in it still, over every reflash of the system
 * image. launchd does not write that file for a program that keeps crashing -- a crash loop is
 * throttled in memory ("service only ran for N seconds. Pushing respawn out by N seconds") and is
 * not written down -- and the file holds a <false/> entry (com.apple.ftp-proxy-embedded), which is
 * the record that path keeps of an explicit enable. So it was written by the enable/disable path,
 * not by the daemon's own failures, and a list of that shape is the one a hand-tuned device carries.
 *
 * The two network jobs beside it are left as they are: this port does not want them on (misd starts
 * its own DHCP server, "unable to start dhcpd: %s"), and a second one on the bridge would not help.
 * Only the icons entry comes out: a boot does not undo an administrator's other choices.
 *
 * The second way is the mode of the folder the store lives in:
 *
 *     040000 4294967294 4294967294  /.../systemgroup.com.apple.lsd.iconscache/Library/Caches
 *     040711        276 4294967294  /.../Library/Caches/com.apple.IconsCache
 *
 * iconservicesagent runs as _iconservices (276) and makes .../Caches/com.apple.IconsCache itself.
 * The 0711 is its own doing: it imports _NSFilePosixPermissions and sets it on the folder it makes,
 * and "Error creating cache folder at path: %@ with error: %@" is the line when it cannot. 0711 is
 * --x for everyone on purpose -- a client that knows a name may walk in and read that file, and no
 * one may list the folder. The files in it are 0644, and the client that reads them is SpringBoard
 * as mobile (501): ISIconCacheConfiguration carries the store URL and a sandbox extension, and
 * +[ISStoreUnit storeUnitWithStoreURL:UUID:] then opens <url>/<UUID>.isdata and maps it. This
 * system has no sandbox, so the mode is the whole answer -- and with 0000 nobody:nogroup on Caches
 * neither side could do anything: the daemon could not make its store there ("Failed to get the
 * real path for: %s"), and SpringBoard could not walk in to read the store it had been handed the
 * URL of. No icons, no crash, and nothing in the log says why. 0755 gives each its half:
 * _iconservices writes, mobile walks through and reads, and the store keeps Apple's 0711.
 *
 * Both steps say what they found, and both are idempotent: a boot with nothing to do says so.
 */

/* Is there "<NAME" (or "</NAME") at AT, followed by what may come after a name in a tag? */
static int
xml_tag_at(const char *text, size_t length, size_t at, const char *name, size_t name_length, int close)
{
	at += 1;
	if (close) {
		if (at >= length || text[at] != '/') {
			return 0;
		}
		at += 1;
	}
	if (at + name_length >= length || strncmp(text + at, name, name_length) != 0) {
		return 0;
	}
	at += name_length;
	return text[at] == '>' || text[at] == '/' || text[at] == ' ' || text[at] == '\t' ||
	    text[at] == '\r' || text[at] == '\n';
}

/* One of the characters an XML plist is written with between its tags. */
static int
xml_space(char c)
{
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/*
 * Where the value that starts at AT ends: the index just past its last '>', or -1 when AT is not
 * the start of a value. What a plist holds is all it has to understand: <true/> and <false/> (the
 * tag is the whole value), a scalar and its close tag (<string>, <real>, <data> ...), and <dict> or
 * <array>, whose end is the tag that closes the one at AT.
 */
static ssize_t
xml_element_end(const char *text, size_t length, size_t at)
{
	size_t name = at + 1, name_end = at + 1, gt, q;

	if (at >= length || text[at] != '<' || at + 1 >= length || text[at + 1] == '/') {
		return -1;
	}
	if (strncmp(text + at, "<!--", 4) == 0) {
		for (q = at + 4; q + 3 <= length; q++) {
			if (strncmp(text + q, "-->", 3) == 0) {
				return (ssize_t)(q + 3);
			}
		}
		return -1;
	}
	while (name_end < length && text[name_end] != '>' && text[name_end] != '/' && !xml_space(text[name_end])) {
		name_end++;
	}
	for (gt = name_end; gt < length && text[gt] != '>'; gt++) {
		/* an attribute of the element (a plist value has none, but read it anyway) */
	}
	if (gt >= length) {
		return -1;
	}
	if (text[gt - 1] == '/') {
		return (ssize_t)(gt + 1);       /* <true/>, <false/>: the tag is the whole value */
	}
	if (xml_tag_at(text, length, at, "dict", 4, 0) || xml_tag_at(text, length, at, "array", 5, 0)) {
		int depth = 1;

		for (q = gt + 1; q < length; q++) {
			if (text[q] != '<') {
				continue;
			}
			if (xml_tag_at(text, length, q, text + name, name_end - name, 1)) {
				if (--depth == 0) {
					for (; q < length && text[q] != '>'; q++) {
					}
					return q < length ? (ssize_t)(q + 1) : -1;
				}
			} else if (xml_tag_at(text, length, q, text + name, name_end - name, 0)) {
				depth++;
			}
		}
		return -1;
	}
	for (q = gt + 1; q < length && text[q] != '>'; q++) {
		/* a scalar: its close tag, and there is no tag inside it */
	}
	return q < length ? (ssize_t)(q + 1) : -1;
}

/* Is the value that starts at AT a <true/>? launchd's disabled.plist holds booleans and nothing else. */
static int
xml_value_true(const char *text, size_t length, size_t at)
{
	size_t name = at + 1, q;

	if (at >= length || text[at] != '<') {
		return 0;
	}
	for (q = name; q < length && text[q] != '>' && text[q] != '/' && !xml_space(text[q]); q++) {
		/* the name of the element */
	}
	if (q - name != 4 || strncmp(text + name, "true", 4) != 0) {
		return 0;
	}
	while (q < length && xml_space(text[q])) {
		q++;
	}
	return q < length && text[q] == '/';    /* the tag closes itself: <true/> */
}

/*
 * Where the entry of LABEL is in an XML disabled.plist: FROM is where the whitespace that leads to
 * its <key> starts, TO the index just past its value, and TRUE when that value is a <true/>. 0 when
 * the label is not there. Only the root dictionary counts: the file is a dictionary of job labels to
 * booleans and nothing else, and a value of another kind is said, not edited.
 */
static int
plist_xml_entry(const char *text, size_t length, const char *label, size_t *from, size_t *to, int *is_true)
{
	size_t label_length = strlen(label);
	int depth = 0;

	for (size_t at = 0; at < length; at++) {
		size_t key, end, value_at;
		ssize_t value;

		if (text[at] != '<') {
			continue;
		}
		if (xml_tag_at(text, length, at, "dict", 4, 0) || xml_tag_at(text, length, at, "array", 5, 0)) {
			depth++;
			continue;
		}
		if (xml_tag_at(text, length, at, "dict", 4, 1) || xml_tag_at(text, length, at, "array", 5, 1)) {
			depth--;
			continue;
		}
		if (depth != 1 || strncmp(text + at, "<key>", 5) != 0) {
			continue;
		}
		for (key = at + 5, end = key; end < length && text[end] != '<'; end++) {
			/* the text of the key, up to its close tag */
		}
		if (end - key != label_length || strncmp(text + key, label, label_length) != 0) {
			continue;
		}
		for (value_at = end + 6; value_at < length && xml_space(text[value_at]); value_at++) {
			/* past "</key>", and then the whitespace before the value */
		}
		value = xml_element_end(text, length, value_at);
		if (value < 0) {
			return 0;
		}
		*is_true = xml_value_true(text, length, value_at);
		*to = (size_t)value;
		for (*from = at; *from > 0 && xml_space(text[*from - 1]); (*from)--) {
			/* the indentation of the entry goes with it */
		}
		return 1;
	}
	return 0;
}

/* A number a binary plist keeps big-endian, of SIZE bytes. */
static unsigned long long
be_number(const unsigned char *bytes, int size)
{
	unsigned long long value = 0;

	for (int i = 0; i < size; i++) {
		value = (value << 8) | bytes[i];
	}
	return value;
}

/* What a binary plist is: its trailer, which says where everything else is. */
struct bplist {
	const unsigned char *bytes;
	size_t length;
	int offset_size, ref_size;
	unsigned long long objects, top, table;
};

/*
 * The trailer of a binary plist, checked: six unused bytes, the sizes of an offset and of an object
 * reference, the number of objects, the root (the top object), and where the offset table is. A file
 * that does not agree with it is refused rather than read further: the caller then leaves it alone.
 */
static int
bplist_open(struct bplist *pl, const unsigned char *bytes, size_t length)
{
	size_t trailer;

	if (length < 40 || memcmp(bytes, "bplist00", 8) != 0) {
		return 0;
	}
	trailer = length - 32;
	pl->bytes = bytes;
	pl->length = length;
	pl->offset_size = bytes[trailer + 6];
	pl->ref_size = bytes[trailer + 7];
	pl->objects = be_number(bytes + trailer + 8, 8);
	pl->top = be_number(bytes + trailer + 16, 8);
	pl->table = be_number(bytes + trailer + 24, 8);
	return pl->offset_size >= 1 && pl->offset_size <= 8 && pl->ref_size >= 1 && pl->ref_size <= 8 &&
	    pl->objects > 0 && pl->objects <= 4096 && pl->top < pl->objects && pl->table < length &&
	    pl->table + pl->objects * (unsigned long long)pl->offset_size <= length;
}

/* Where object NUMBER is, 0 when there is no such object. */
static int
bplist_object(struct bplist *pl, unsigned long long number, size_t *at)
{
	unsigned long long entry;

	if (number >= pl->objects) {
		return 0;
	}
	entry = pl->table + number * (unsigned long long)pl->offset_size;
	if (entry + (unsigned long long)pl->offset_size > pl->length) {
		return 0;
	}
	*at = (size_t)be_number(pl->bytes + entry, pl->offset_size);
	return *at < pl->length;
}

/*
 * The payload of the object at AT, and the count it holds. A count of 15 is not in the marker: it is
 * an integer object of its own just after it (a string of 300 bytes says 15, then 300).
 */
static int
bplist_body(struct bplist *pl, size_t at, size_t *body, unsigned long long *count)
{
	unsigned char marker = pl->bytes[at], low = marker & 0x0F, integer;
	int size;

	*body = at + 1;
	if (low != 0x0F) {
		*count = low;
		return 1;
	}
	if (at + 2 > pl->length) {
		return 0;
	}
	integer = pl->bytes[at + 1];
	size = 1 << (integer & 0x0F);
	if ((integer >> 4) != 0x1 || size > 8 || at + 2 + (size_t)size > pl->length) {
		return 0;
	}
	*count = be_number(pl->bytes + at + 2, size);
	*body = at + 2 + (size_t)size;
	return 1;
}

/* A disabled.plist read out of its binary form: a job label of the root dictionary and its bit. */
#define PLIST_ENTRIES   64
#define PLIST_NAME      128

struct plist_entry {
	char name[PLIST_NAME];
	int value;
};

/*
 * The root dictionary of a binary plist, when it is what disabled.plist is: a label and a boolean
 * per entry, nothing else. Anything else -- a nested container, a string, a label that would not
 * survive being written into XML -- and this says 0 instead of losing what it does not understand.
 */
static int
plist_bin_entries(struct bplist *pl, struct plist_entry *entries, int *count)
{
	size_t root, body, at, key_body;
	unsigned long long total, key_length, value;

	if (!bplist_object(pl, pl->top, &root) || (pl->bytes[root] >> 4) != 0xD ||
	    !bplist_body(pl, root, &body, &total)) {
		return 0;
	}
	if (total > PLIST_ENTRIES || body + total * (unsigned long long)pl->ref_size * 2 > pl->length) {
		return 0;
	}
	for (unsigned long long i = 0; i < total; i++) {
		unsigned long long keys = body, values = body + total * (unsigned long long)pl->ref_size;

		if (!bplist_object(pl, be_number(pl->bytes + keys + i * pl->ref_size, pl->ref_size), &at) ||
		    (pl->bytes[at] >> 4) != 0x5 || !bplist_body(pl, at, &key_body, &key_length)) {
			return 0;
		}
		if (key_length == 0 || key_length >= PLIST_NAME || key_body + key_length > pl->length) {
			return 0;
		}
		for (unsigned long long c = 0; c < key_length; c++) {
			unsigned char character = pl->bytes[key_body + c];

			if (character < 0x20 || character > 0x7E || character == '<' || character == '>' ||
			    character == '&') {
				return 0;       /* not a job label, or not one XML can hold as it is */
			}
			entries[i].name[c] = (char)character;
		}
		entries[i].name[key_length] = 0;
		value = be_number(pl->bytes + values + i * pl->ref_size, pl->ref_size);
		if (!bplist_object(pl, value, &at) || (pl->bytes[at] != 0x08 && pl->bytes[at] != 0x09)) {
			return 0;
		}
		entries[i].value = pl->bytes[at] == 0x09;
	}
	*count = (int)total;
	return 1;
}

/* TEXT added to BUFFER at *AT (kept as a string); 0 when it does not fit. */
static int
plist_add(char *buffer, size_t size, size_t *at, const char *text)
{
	size_t length = strlen(text);

	if (*at + length >= size) {
		return 0;
	}
	memcpy(buffer + *at, text, length);
	*at += length;
	buffer[*at] = 0;
	return 1;
}

/*
 * The entries as the file launchd itself writes it (CFPropertyListWrite: tabs, the DOCTYPE, a newline
 * after every line), without the one label DROP names. The length, or 0 when it does not fit.
 */
static size_t
plist_xml_from(const struct plist_entry *entries, int count, const char *drop, char *buffer, size_t size)
{
	size_t at = 0;

	if (!plist_add(buffer, size, &at, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
	    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
	    "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
	    "<plist version=\"1.0\">\n<dict>\n")) {
		return 0;
	}
	for (int i = 0; i < count; i++) {
		if (strcmp(entries[i].name, drop) == 0) {
			continue;
		}
		if (!plist_add(buffer, size, &at, "\t<key>") || !plist_add(buffer, size, &at, entries[i].name) ||
		    !plist_add(buffer, size, &at, "</key>\n\t") ||
		    !plist_add(buffer, size, &at, entries[i].value ? "<true/>\n" : "<false/>\n")) {
			return 0;
		}
	}
	return plist_add(buffer, size, &at, "</dict>\n</plist>\n") ? at : 0;
}

/* TEXT to PATH, whole or not at all: a temporary file beside it, then rename() over it. */
static int
write_atomic(const char *path, const char *text, size_t length, int mode, int uid, int gid)
{
	const char *temp = join(path, ".hakios-new", "");
	ssize_t written;
	int fd, ok;

	fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC, mode);
	if (fd < 0) {
		printf("  %s: %s\n", temp, strerror(errno));
		return 0;
	}
	written = write(fd, text, length);
	ok = written == (ssize_t)length;
	close(fd);
	if (!ok) {
		printf("  %s: %lld of %zu bytes written\n", temp, (long long)written, length);
		unlink(temp);
		return 0;
	}
	/* the owner and the mode after the content: what launchd is to find is a root's file of 0644 */
	ok = chown(temp, uid, gid) == 0 && chmod(temp, mode) == 0 && rename(temp, path) == 0;
	if (!ok) {
		printf("  %s: %s\n", path, strerror(errno));
		unlink(temp);
	}
	return ok;
}

/*
 * What launchd will read, after a write: the file is read again and the label looked for. It is XML
 * either way by then -- launchd's own form -- so one look answers for both.
 */
static void
icons_disabled_verify(void)
{
	static char text[16384];
	ssize_t length = read_whole(ICONS_DISABLED, text, sizeof(text));
	size_t from, to;
	int is_true = 0;

	if (length < 0) {
		printf("  %s: %s\n", ICONS_DISABLED, strerror(errno));
		return;
	}
	if (strncmp(text, "bplist00", 8) == 0) {
		printf("  %s: a binary plist came back: not checked\n", ICONS_DISABLED);
		return;
	}
	if (!plist_xml_entry(text, (size_t)length, ICONS_LABEL, &from, &to, &is_true) || !is_true) {
		printf("  %s: %s is not disabled by it now\n", ICONS_DISABLED, ICONS_LABEL);
	} else {
		printf("  %s: %s is still true after the write\n", ICONS_DISABLED, ICONS_LABEL);
	}
}

/*
 * disabled.plist in its binary form, which launchd does not write itself but a tool may have left
 * there. The entries of its root dictionary are read out and the file written again in launchd's own
 * XML form without the icons job: the same file, the same jobs, and what launchd's own exporter would
 * have made of it at its next write anyway. A binary file of another shape is left alone and said so.
 */
static void
icons_disabled_fix_binary(char *text, size_t length)
{
	static struct plist_entry entries[PLIST_ENTRIES];
	static char fixed[16384];
	struct bplist pl;
	size_t out_length;
	int count = 0, state = 0;    /* 1: disabled, -1: a false value, 0: not in the file */

	if (!bplist_open(&pl, (const unsigned char *)text, length) ||
	    !plist_bin_entries(&pl, entries, &count)) {
		printf("  %s: a binary plist of a shape this does not read: left alone\n", ICONS_DISABLED);
		return;
	}
	for (int i = 0; i < count; i++) {
		if (strcmp(entries[i].name, ICONS_LABEL) == 0) {
			state = entries[i].value ? 1 : -1;
		}
	}
	if (state <= 0) {
		printf("  %s: %s is %s\n", ICONS_DISABLED, ICONS_LABEL,
		    state == 0 ? "not in it" : "already a false value");
		return;
	}
	out_length = plist_xml_from(entries, count, ICONS_LABEL, fixed, sizeof(fixed));
	if (out_length == 0) {
		printf("  %s: %d entries do not fit: left alone\n", ICONS_DISABLED, count);
		return;
	}
	printf("  %s: %d entries, %s taken out: written again as XML (%zu bytes)\n", ICONS_DISABLED, count,
	    ICONS_LABEL, out_length);
	if (write_atomic(ICONS_DISABLED, fixed, out_length, 0644, 0, 0)) {
		icons_disabled_verify();
	}
}

/*
 * launchd's list of disabled jobs: the icons daemon comes out of it. The XML case is edited where it
 * is -- everything but the one entry is copied byte for byte, the DOCTYPE and the other jobs with it
 * -- so a file launchd wrote stays a file launchd wrote.
 */
static void
icons_disabled_fix(void)
{
	static char text[16384], fixed[16384];
	ssize_t length = read_whole(ICONS_DISABLED, text, sizeof(text));
	size_t from = 0, to = 0;
	int is_true = 0;

	if (length < 0) {
		printf("  %s: %s: nothing is disabled by launchd\n", ICONS_DISABLED, strerror(errno));
		return;
	}
	if ((size_t)length >= sizeof(text) - 1) {
		printf("  %s: %lld bytes, more than this reads: left alone\n", ICONS_DISABLED, (long long)length);
		return;
	}
	if (strncmp(text, "bplist00", 8) == 0) {
		icons_disabled_fix_binary(text, (size_t)length);
		return;
	}
	if (!plist_xml_entry(text, (size_t)length, ICONS_LABEL, &from, &to, &is_true)) {
		printf("  %s: %s is not disabled\n", ICONS_DISABLED, ICONS_LABEL);
		return;
	}
	if (!is_true) {
		printf("  %s: %s is there with a value that is not <true/>: left as it is\n", ICONS_DISABLED,
		    ICONS_LABEL);
		return;
	}
	/* the file without the entry, before anything is done to TEXT: the byte at TO is the first
	 * one of the rest of the file, and the copy has to have it */
	memcpy(fixed, text, from);
	memcpy(fixed + from, text + to, (size_t)length - to);
	/* and what goes is printed as it stood, ended where its value begins: the record of the change
	 * (a zero where TO is only ends the string this prints, and comes after the copy) */
	text[to] = 0;
	printf("  %s: removing \"%s\"\n", ICONS_DISABLED, text + from);
	if (write_atomic(ICONS_DISABLED, fixed, from + (size_t)length - to, 0644, 0, 0)) {
		icons_disabled_verify();
	}
}

/*
 * Whether UID and GID may walk to PATH and read it, by the mode bits alone: this system has no
 * sandbox, so a client gets the plain answer (repair_system_groups says the same of the containers).
 * The component that says no is put in STOP. Root is not asked about: a folder of 0000 is wrong for
 * the users who are not root, and root would not see it.
 */
static int
reachable_by(const char *path, int uid, int gid, char *stop, size_t stop_size)
{
	char part[512];
	struct stat st;
	size_t at = 1;

	*stop = 0;
	for (;;) {
		const char *slash = strchr(path + at, '/');
		size_t end = slash != NULL ? (size_t)(slash - path) : strlen(path);
		unsigned mode, bits;

		if (end == 0 || end >= sizeof(part) || end >= stop_size) {
			return 0;               /* a path this does not hold: nothing said about it */
		}
		memcpy(part, path, end);
		part[end] = 0;
		strcpy(stop, part);
		if (stat(part, &st) != 0) {
			return 0;
		}
		mode = st.st_mode & 07777;
		bits = st.st_uid == (unsigned)uid ? (mode >> 6) & 7 :
		    st.st_gid == (unsigned)gid ? (mode >> 3) & 7 : mode & 7;
		if (slash == NULL) {
			return (st.st_mode & S_IFMT) == S_IFREG && (bits & 4) != 0;
		}
		if ((st.st_mode & S_IFMT) != S_IFDIR || (bits & 1) == 0) {
			return 0;
		}
		at = end + 1;
	}
}

/*
 * The folder the icon cache is in: 0755, and the daemon's own user as its owner -- the two halves of
 * the answer, because iconservicesagent has to make its store there and SpringBoard has to walk
 * through it to read that store. The container above keeps root's ownership (containermanagerd's and
 * its own) and Library belongs to mobile, as repair_system_groups leaves them.
 */
static void
icons_cache_fix(void)
{
	static const struct {
		const char *path;
		int owner;              /* -1: whoever owns it now */
	} want[] = {
		{ ICONS_CONTAINER, -1 },
		{ ICONS_CONTAINER "/Library", ICONS_MOBILE },
		{ ICONS_CACHES, ICONS_UID },
	};
	struct stat st;

	if (mkdir(ICONS_CACHES, 0755) == 0) {
		printf("  %s: made 0755\n", ICONS_CACHES);
	} else if (errno != EEXIST) {
		printf("  %s: %s: there is no icon cache container\n", ICONS_CACHES, strerror(errno));
		return;
	}
	for (unsigned i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
		if (lstat(want[i].path, &st) != 0) {
			printf("  %s: %s\n", want[i].path, strerror(errno));
			continue;
		}
		if (want[i].owner >= 0 &&
		    (st.st_uid != (unsigned)want[i].owner || st.st_gid != (unsigned)want[i].owner)) {
			printf("  %s: uid %u gid %u -> %d:%d\n", want[i].path, (unsigned)st.st_uid,
			    (unsigned)st.st_gid, want[i].owner, want[i].owner);
			if (chown(want[i].path, want[i].owner, want[i].owner) != 0) {
				printf("  %s: chown: %s\n", want[i].path, strerror(errno));
			}
		}
		if ((st.st_mode & 07777) != 0755) {
			printf("  %s: mode %04o -> 0755\n", want[i].path, (int)(st.st_mode & 07777));
			if (chmod(want[i].path, 0755) != 0) {
				printf("  %s: chmod: %s\n", want[i].path, strerror(errno));
			}
		}
	}
}

/* What the store holds, and whether mobile may read it: what the icons of a boot depend on. */
static void
icons_store_report(void)
{
	static const char *const files[] = { ICONS_STORE "/store.index", ICONS_STORE "/__cache_info__",
		ICONS_STORE "/store-source-registry.map" };
	static char buf[8192];
	char first[512] = "", stop[512];
	struct stat st;
	off_t position = 0;
	ssize_t n;
	int fd, isdata = 0;

	for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		if (stat(files[i], &st) == 0) {
			printf("  %s: mode %04o uid %u gid %u %8lld bytes\n", files[i], (int)(st.st_mode & 07777),
			    (unsigned)st.st_uid, (unsigned)st.st_gid, st.st_size);
		} else {
			printf("  %s: %s\n", files[i], strerror(errno));
		}
	}
	fd = open(ICONS_STORE, O_RDONLY | O_DIRECTORY, 0);
	while (fd >= 0 && (n = getdirentries(fd, buf, sizeof(buf), &position)) > 0) {
		for (ssize_t at = 0; at < n;) {
			struct dirent *de = (struct dirent *)(buf + at);
			size_t name_length;

			if (de->d_reclen == 0) {
				break;          /* a directory that reads short: nothing more to count */
			}
			at += de->d_reclen;
			name_length = strlen(de->d_name);
			if (name_length < 7 || strcmp(de->d_name + name_length - 7, ".isdata") != 0) {
				continue;
			}
			isdata++;
			if (first[0] == 0) {
				strcpy(first, join(ICONS_STORE, "/", de->d_name));
			}
		}
	}
	if (fd >= 0) {
		close(fd);
	}
	printf("  %s: %d icon image(s)\n", ICONS_STORE, isdata);
	if (isdata == 0) {
		/* nothing to read is not a fault: the daemon builds the store again, one icon at a time */
		printf("  the store is empty: iconservicesagent builds it again\n");
		return;
	}
	if (reachable_by(ICONS_STORE "/store.index", ICONS_MOBILE, ICONS_MOBILE, stop, sizeof(stop))) {
		printf("  mobile can read the store index\n");
	} else {
		printf("  mobile cannot reach %s: the icons will be blank\n", stop);
	}
	if (reachable_by(first, ICONS_MOBILE, ICONS_MOBILE, stop, sizeof(stop))) {
		printf("  mobile can read an icon image (%s)\n", first);
	} else {
		printf("  mobile cannot reach %s: no icon can be mapped\n", stop);
	}
}

/*
 * The two halves of the icons in one place, before launchd runs. It is icons_fix=1's work and no
 * other boot's: without the boot-arg nothing is touched, and the log says what the boot is about to
 * lose.
 */
static void
icons_fix(void)
{
	const char *asked = boot_arg("icons_fix");
	if (asked == NULL && boot_number("vayu_net_f15", 0) != 0) asked = "1";
	struct stat st;

	if (asked == NULL || strcmp(asked, "0") == 0) {
		if (stat(ICONS_CACHES, &st) == 0 && (st.st_mode & 07777) != 0755) {
			printf("init: %s is mode %04o: the icons will be blank (icons_fix=1 repairs it)\n",
			    ICONS_CACHES, (int)(st.st_mode & 07777));
		}
		return;
	}
	printf("\n-- the home screen's icons (icons_fix=%s) --\n", asked);
	icons_cache_fix();
	icons_disabled_fix();
	icons_store_report();
}


/* ---- t13 (vayu_hotspot=1, default 0: nothing below is done) ------------------------------------ */

/*
 * misd builds the whole hotspot data plane itself once CoreTelephony tells it the tethering PDP is
 * active: bridge100, its member interfaces, the bridge address, the DHCP and RA jobs, the PF nat
 * rule (its own strings: "mis_bridge_add", "unable to start dhcpd", "unable to start rtadvd",
 * "query of PF states returned error status", "EnablePFLog").  Three things it cannot do:
 *
 *  - a launchd job the system database marks Disabled is not started by launchd.  bootpd is marked
 *    so (var/db/com.apple.xpc.launchd/disabled.plist, read back from the phone: com.apple.bootpd ->
 *    true, com.apple.dhcp6d -> true), and a hotspot with no DHCP server hands its clients no
 *    address.  The one value is rewritten and every other byte of the file, its mode and its owner
 *    stay as they were.  dhcp6d is left alone: the WDS interface is IPv4-only by construction
 *    (vayu_ipv4_only=1), so there is no prefix for it to serve.
 *
 *  - net.inet.ip.forwarding is 0, so a packet bridged in from a hotspot client is not forwarded to
 *    pdp_ip0 at all, whatever the PF rule says.  It is the kernel's own switch (V_ipforwarding) and
 *    this is where the port turns it on -- before launchd, so the first packet after the toggle is
 *    forwarded.  IPv6 forwarding stays 0 with it.
 *
 *  - nothing has said whether this kernel can do the two things misd asks of it.  PF is a /dev/pf
 *    and net.pf.*; the bridge is net.link.bridge.*.  Both are reported here, so a run that stops
 *    half way says which of them was missing instead of leaving it to be guessed.
 */
static void
hotspot_clear_disabled(const char *path, const char *label)
{
	static char buf[8192], out[8192];
	char needle[160];
	const char *pfx = "<key>", *sfx = "</key>";
	size_t label_len = strlen(label);
	size_t head = 5U + label_len + 6U;      /* "<key>" + label + "</key>", terminator included */
	size_t n, at = 0, off, value_at = 0, value_len = 0, wrote = 0, i;
	ssize_t got;
	int was_true = 0;
	int fd;
	struct stat st;

	if (head >= sizeof(needle)) {
		printf("  %s: the label does not fit (%zu bytes); left alone\n", label, label_len);
		return;
	}
	memcpy(needle, pfx, 5);
	memcpy(needle + 5, label, label_len);
	memcpy(needle + 5 + label_len, sfx, 7);
	got = read_whole(path, buf, sizeof(buf));
	if (got <= 0) {
		printf("  %s: %s: %s\n", label, path, got < 0 ? strerror(errno) : "empty");
		return;
	}
	n = (size_t)got;
	/* the key, looked for with the calls this file already makes: strncmp over the buffer */
	for (i = 0; i + head <= n; i++) {
		if (strncmp(buf + i, needle, head) == 0) {
			at = i + head;
			break;
		}
	}
	if (at == 0) {
		printf("  %s: not in %s (the job is not disabled; nothing to clear)\n", label, path);
		return;
	}
	for (i = at; i < n; i++) {
		if (strncmp(buf + i, "<true/>", 7) == 0) {
			value_at = i;
			value_len = 7;
			was_true = 1;
			break;
		}
		if (strncmp(buf + i, "<false/>", 8) == 0) {
			value_at = i;
			value_len = 8;
			was_true = 0;
			break;
		}
	}
	if (value_len == 0) {
		printf("  %s: no <true/> or <false/> after the key in %s; left alone\n", label, path);
		return;
	}
	if (!was_true) {
		printf("  %s: already enabled in %s\n", label, path);
		return;
	}
	if (stat(path, &st) != 0) {
		st.st_mode = 0644;
	}
	/* the head, the new value, the tail: every other byte of the file stays as it was */
	for (off = 0; off < value_at && wrote < sizeof(out); off++) {
		out[wrote++] = buf[off];
	}
	for (i = 0; "<false/>"[i] != 0 && wrote < sizeof(out); i++) {
		out[wrote++] = "<false/>"[i];
	}
	for (off = value_at + value_len; off < n && wrote < sizeof(out); off++) {
		out[wrote++] = buf[off];
	}
	fd = open(path, O_WRONLY | O_TRUNC, 0);
	if (fd < 0) {
		printf("  %s: %s cannot be written: %s\n", label, path, strerror(errno));
		return;
	}
	if (write(fd, out, wrote) != (ssize_t)wrote) {
		printf("  %s: short write on %s: %s\n", label, path, strerror(errno));
	}
	close(fd);
	(void)chmod(path, (int)(st.st_mode & 07777));
	printf("  %s: Disabled cleared in %s (launchd starts it when misd submits it)\n", label, path);
}

static int
hotspot_sysctl(const char *name, int value)
{
	return sysctlbyname(name, NULL, NULL, &value, sizeof(value)) == 0;
}

static int
hotspot_sysctl_present(const char *name)
{
	size_t size = 0;

	return sysctlbyname(name, NULL, &size, NULL, 0) == 0;
}

static void
hotspot_prepare(void)
{
	static const char *const disabled = "/private/var/db/com.apple.xpc.launchd/disabled.plist";
	struct stat st;

	printf("\n-- Personal Hotspot: the data plane of the modem (t13) --\n");
	/* F41_09_INIT_HOTSPOT_PREPARE: include vayu_f39_net/vayu_f41_conn + un-disable misd & log DNS */
	long umb_hs = (boot_number("vayu_f38", 0) != 0 || boot_number("vayu_f39_net", 0) != 0 ||
	    boot_number("vayu_f41_conn", 0) != 0) ? 1 : 0;
	long hf_def = boot_number("vayu_hotspot_fix", umb_hs);
	if (boot_number("vayu_hotspot", (boot_number("vayu_net_f15", 0) != 0 || hf_def != 0) ? 1 : 0) == 0) {
		printf("  vayu_hotspot=0: nothing is changed; the hotspot is where it was\n");
		return;
	}
	hotspot_clear_disabled(disabled, "com.apple.bootpd");
	hotspot_clear_disabled(disabled, "com.apple.MobileInternetSharing");
	printf("  /usr/sbin/mDNSResponder: %s (hotspot DNS proxy on bridge100:53)\n",
	    stat("/usr/sbin/mDNSResponder", &st) == 0 ? "present" : "MISSING");
	printf("  com.apple.dhcp6d: %s (left alone: the PDP interface is IPv4 only)\n",
	    hotspot_sysctl_present("net.inet6.ip6.forwarding") ? "in the kernel" : "not in the kernel");
	printf("  net.inet.ip.forwarding=1: %s\n",
	    hotspot_sysctl("net.inet.ip.forwarding", 1) ? "set" :
	    "the kernel has no such sysctl (IP forwarding was not built in)");
	printf("  net.inet6.ip6.forwarding=0: %s\n",
	    hotspot_sysctl("net.inet6.ip6.forwarding", 0) ? "set" : "not there");
	printf("  /dev/pf: %s\n", stat("/dev/pf", &st) == 0 ?
	    "present (PF is in this kernel; misd installs its nat rule through it)" :
	    "MISSING (no PF in this kernel: a hotspot would have no NAT at all)");
	printf("  if_bridge: %s\n", hotspot_sysctl_present("net.link.bridge.inherit_mac") ?
	    "present (misd can create bridge100 and add its members)" :
	    "MISSING (no bridge in this kernel: the hotspot has nowhere to put its clients)");
	printf("  /usr/libexec/misd: %s\n", stat("/usr/libexec/misd", &st) == 0 ? "present" : "MISSING");
	printf("  /usr/libexec/bootpd: %s\n", stat("/usr/libexec/bootpd", &st) == 0 ? "present" :
	    "MISSING (misd's DHCP job has nothing to start: the hotspot clients get no address)");
	printf("  /usr/sbin/rtadvd: %s\n", stat("/usr/sbin/rtadvd", &st) == 0 ? "present" :
	    "not there (only IPv6 hotspots need it)");
}

/* ---- n04 AirDrop f38 (vayu_sharingd_fix=1 / vayu_airdrop_f38=1, default 0) ---------------- */
#include "vayu_airdrop_plist.h"
#include "vayu_i16_f46_15_logic.h"
#ifndef X_OK
#define X_OK 1
#endif /* F46_15_I16_FIXES */

static int
airdrop_write_file(const char *path, const char *data, size_t len)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) return -1;
	ssize_t w = write(fd, data, len);
	close(fd);
	(void)chmod(path, 0644);
	return (w == (ssize_t)len) ? 0 : -1;
}

static int
airdrop_copy_file(const char *src, const char *dst, char *buf, size_t bsz)
{
	int in_fd = open(src, O_RDONLY, 0);
	if (in_fd < 0) return -1;
	int out_fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (out_fd < 0) { close(in_fd); return -1; }
	int rc = 0;
	for (;;) {
		ssize_t r = read(in_fd, buf, bsz);
		if (r == 0) break;
		if (r < 0) { rc = -1; break; }
		ssize_t off = 0;
		while (off < r) {
			ssize_t w = write(out_fd, buf + off, (size_t)(r - off));
			if (w <= 0) { rc = -1; break; }
			off += w;
		}
		if (rc < 0) break;
	}
	close(out_fd);
	close(in_fd);
	if (rc == 0) (void)chmod(dst, 0644);
	return rc;
}

static int
airdrop_copy_dir_files(const char *src_dir, const char *dst_dir, char *io_buf, size_t io_bsz, bool verbose)
{
	static char dbuf[8192];
	char name[256], spath[512], dpath[512];
	struct stat st;
	off_t pos = 0;
	ssize_t n;
	int count = 0;
	int fd = open(src_dir, O_RDONLY | O_DIRECTORY, 0);
	if (fd < 0) return -1;
	while ((n = getdirentries(fd, dbuf, sizeof(dbuf), &pos)) > 0) {
		for (char *p = dbuf; p < dbuf + n;) {
			struct dirent *de = (struct dirent *)(void *)p;
			size_t len = de->d_namlen;
			if (de->d_reclen == 0) break;
			p += de->d_reclen;
			if (len == 0 || len >= sizeof(name) || de->d_name[0] == '.') continue;
			memcpy(name, de->d_name, len);
			name[len] = 0;
			strcpy(spath, join(src_dir, "/", name));
			strcpy(dpath, join(dst_dir, "/", name));
			if (stat(spath, &st) != 0 || (st.st_mode & S_IFMT) != S_IFREG) continue;
			if (airdrop_copy_file(spath, dpath, io_buf, io_bsz) == 0) {
				if (verbose) {
					printf("  override %s (%llu B)\n", name, (unsigned long long)st.st_size);
				}
				count++;
			}
		}
	}
	close(fd);
	return count;
}

static void
airdrop_daemons_prepare(void)
{
	static char in_buf[32768], out_buf[32768];
	const char *overlay = "/tmp/hakios_airdrop_ld";
	const char *ld_dir = "/System/Library/LaunchDaemons";
	const char *ov_src = "/redwood/etc/airdrop-ld-f38";
	int f38 = boot_number("vayu_airdrop_f38", 0);
	int fix = boot_number("vayu_sharingd_fix", f38 != 0 ? 1 : 0);
	int copied = 0, patched = 0;
	struct stat st;

	if (fix == 0) {
		return;
	}
	printf("\n-- AirDrop LaunchDaemons overlay (vayu_sharingd_fix=%d vayu_airdrop_f38=%d) --\n", fix, f38);
	(void)mkdir(overlay, 0755);

	copied = airdrop_copy_dir_files(ld_dir, overlay, in_buf, sizeof(in_buf), false);
	if (copied < 0) {
		printf("  open %s failed: %s (leaving LaunchDaemons untouched)\n", ld_dir, strerror(errno));
		return;
	}

	{
		static char tmp_buf[32768];
		struct vayu_f47_resolve_stats f47_st;
		static const char *const f47_idswake_plists[] = {
			"/com.apple.sharingd.plist",
			"/com.apple.rapportd.plist",
		};
		/* F47-04: runtime sharingd/rapportd/mDNSResponder idswake sanitizer */
		patched = airdrop_copy_dir_files(ov_src, overlay, in_buf, sizeof(in_buf), true);
		if (patched < 0) {
			patched = 0;
		}
		for (size_t i = 0; i < sizeof(f47_idswake_plists) / sizeof(f47_idswake_plists[0]); i++) {
			const char *rel = f47_idswake_plists[i];
			ssize_t n = read_whole(join(overlay, rel, ""), in_buf, sizeof(in_buf) - 1);
			if (n <= 0) {
				continue;
			}
			in_buf[n] = 0;
			size_t out_n = vayu_f47_plist_sanitize_airdrop_daemon(
			    in_buf, (size_t)n, out_buf, sizeof(out_buf),
			    tmp_buf, sizeof(tmp_buf), &f47_st);
			if (out_n > 0 && f47_st.changed &&
			    airdrop_write_file(join(overlay, rel, ""), out_buf, out_n) == 0) {
				printf("  f47-04 %s: +%u/-%u idswake MachServices\n",
				    rel + 1, (unsigned)f47_st.added, (unsigned)f47_st.removed);
				patched++;
			}
		}
		{
			ssize_t n = read_whole(join(overlay, "/com.apple.mDNSResponder.plist", ""), in_buf, sizeof(in_buf) - 1);
			if (n > 0) {
				in_buf[n] = 0;
				size_t out_n = vayu_f47_plist_sanitize_mdns(
				    in_buf, (size_t)n, out_buf, sizeof(out_buf),
				    tmp_buf, sizeof(tmp_buf), &f47_st);
				if (out_n > 0 && f47_st.changed &&
				    airdrop_write_file(join(overlay, "/com.apple.mDNSResponder.plist", ""), out_buf, out_n) == 0) {
					printf("  f47-04 com.apple.mDNSResponder.plist: KeepAlive=true EnablePressuredExit=false\n");
					patched++;
				}
			}
		}
	}

	if (patched > 0 && copied >= 100 && stat(join(overlay, "/com.hakios.sweetd.plist", ""), &st) == 0) {
		if (mount("bindfs", ld_dir, MNT_RDONLY, (void *)overlay) == 0) {
			printf("  mounted full LaunchDaemons overlay (%d copied, %d patched) on %s\n", copied, patched, ld_dir);
		} else {
			printf("  bindfs overlay on %s failed: %s\n", ld_dir, strerror(errno));
		}
	} else {
		printf("  SKIP overlay mount (copied=%d patched=%d) to protect launchd\n", copied, patched);
	}
}

int
main(int argc, char **argv, char **envp)
{
	int fd = open("/dev/console", O_RDWR, 0);

	dup2(fd, 0);
	dup2(fd, 1);
	dup2(fd, 2);
	if (fd > 2) {
		close(fd);
	}

	(void)envp;
	if (argc > 0 && strncmp(argv[0], "/redwood/", 9) == 0) {
		base = "/redwood";
	}
	/* F46-15 (R46-01 P1-5): native jbreg runner -- eliminates exit(78) ENOENT /var/jb/bin/sh */
	if (getpid() != 1 && argc > 1 && strcmp(argv[1], "--jbreg") == 0) {
		struct stat jst;
		struct vayu_f46_15_jbreg_plan plan;
		bool has_apps = (stat("/private/preboot/jb-rw/Applications", &jst) == 0 &&
		    (jst.st_mode & S_IFMT) == S_IFDIR);
		bool has_uicache = (stat("/var/jb/usr/bin/uicache", &jst) == 0 && (jst.st_mode & 0111) != 0);
		bool has_ls = (stat("/redwood/bin/ls_rebuild", &jst) == 0 && (jst.st_mode & 0111) != 0);
		vayu_f46_15_jbreg_plan_build(has_apps, has_uicache, has_ls, &plan);
		if (plan.write_metal_clients) {
			int mfd = open("/private/var/tmp/HakiosMetal.clients", O_WRONLY | O_CREAT | O_TRUNC, 0644);
			if (mfd >= 0) {
				static const char client[] = "BrawlStars\n";
				(void)write(mfd, client, sizeof(client) - 1);
				(void)chmod("/private/var/tmp/HakiosMetal.clients", 0644);
				close(mfd);
			}
		}
		if (!plan.run_uicache) {
			printf("jbreg(f46-15): /var/jb prefix/uicache absent (apps=%d uicache=%d); skipping uicache cleanly\n",
			    has_apps ? 1 : 0, has_uicache ? 1 : 0);
		} else {
			char dbuf[8192], aname[256], apath[512];
			off_t dpos = 0;
			ssize_t dn;
			int dfd;
			for (int _si = 0; _si < 45; _si++) { usleep(500000u); usleep(500000u); }
			dfd = open("/private/preboot/jb-rw/Applications", O_RDONLY | O_DIRECTORY, 0);
			while (dfd >= 0 && (dn = getdirentries(dfd, dbuf, sizeof(dbuf), &dpos)) > 0) {
				for (char *dp = dbuf; dp < dbuf + dn;) {
					struct dirent *de = (struct dirent *)(void *)dp;
					size_t dlen = de->d_namlen;
					if (de->d_reclen == 0) break;
					dp += de->d_reclen;
					if (dlen < 5 || dlen >= sizeof(aname) || strncmp(de->d_name + dlen - 4, ".app", 4) != 0) continue;
					memcpy(aname, de->d_name, dlen);
					aname[dlen] = 0;
					strcpy(apath, join("/private/preboot/jb-rw/Applications/", aname, ""));
					for (int attempt = 1; attempt <= 15; attempt++) {
						char *const ua[] = { "/var/jb/usr/bin/uicache", "-p", apath, NULL };
						char *const ue[] = { "PATH=/var/jb/usr/sbin:/var/jb/usr/bin:/var/jb/sbin:/var/jb/bin:/usr/sbin:/usr/bin:/sbin:/bin", NULL };
						pid_t up = fork();
						if (up == 0) { execve(ua[0], ua, ue); _exit(127); }
						int ust = 0;
						if (up > 0 && wait4(up, &ust, 0, NULL) > 0 && ust == 0) {
							printf("jbreg(f46-15): REGISTERED %s (try %d)\n", apath, attempt);
							break;
						}
						for (int _si = 0; _si < 4; _si++) { usleep(500000u); usleep(500000u); }
					}
				}
			}
			if (dfd >= 0) close(dfd);
		}
		if (plan.run_ls_rebuild) {
			static const char *const ls_apps[] = { "--app=org.coolstar.SileoStore", "--app=com.tigisoftware.Filza" };
			for (unsigned li = 0; li < 2; li++) {
				char *const la[] = { "/redwood/bin/ls_rebuild", (char *)ls_apps[li], NULL };
				char *const le[] = { "PATH=/usr/sbin:/usr/bin:/sbin:/bin", NULL };
				pid_t lp = fork();
				if (lp == 0) { execve(la[0], la, le); _exit(127); }
				if (lp > 0) { int lst = 0; (void)wait4(lp, &lst, 0, NULL); }
			}
		}
		return plan.exit_code;
	}
	/* Not process 1: a command runner, "init FILE" (this is how a launchd job runs a list of commands). */
	if (getpid() != 1) {
		if (argc > 1) {
			run_rc(argv[1]);
		}
		return 0;
	}

	printf("\n=== init: process %d, started as %s ===\n", getpid(), argc > 0 ? argv[0] : "?");
	{
		const char *dev = boot_arg("root_apfs");

		if (dev != NULL) {
			flash_root(dev);
		} else {
			/* the root is the system image; its plug-in directory is as old as the image (see
			 * bind_audio_plugins) and so are its applications (see bind_applications) */
			bind_audio_plugins();
			bind_metal_plugin("/System/Library/Extensions");
			bind_applications("/Applications");
		}
	}

	show_system();
	mount_writable();
	configure_wire_limit();
	restore_var();
	var_hfs_keep();
	/* F46_17_UFS_VAR_HARDENING */
	var_hfs_clean_keep();
	if (var_hfs_failed) {
		var_write_line(VAR_RAMFS_MARKER, "ephemeral-ramfs-fallback", -1);
	}
	/*
	 * The store brings back the modes of the last boot, and a container containermanagerd made
	 * for root stays root's: give the shared ones back to mobile before any daemon runs.
	 */
	printf("\n-- the shared system group containers --\n");
	repair_system_groups();
	vayu_f39_prepare_replay_cc();
	repair_system_data_containers_f38();
	test_files();
	test_writable();
	test_memory();
	test_processes();
	test_dynamic();
	test_devices();
	test_time();

	printf("\n=== %d checks, %d failed ===\n", checks, failures);
	/* daemons that do not run as root get the console as their standard error too */
	chmod("/dev/console", 0666);
	configure_inject();
	wifi_pmk_prepare();
	hotspot_prepare();
	airdrop_daemons_prepare();
	configure_vnodes();
	/*
	 * The two children the run may want behind it (jb_prep=1, sapd=1: each off unless asked for), started
	 * before this process becomes launchd: neither is waited for, and both survive the exec.
	 */
	/* Native MobileGestalt cache update BEFORE launchd starts (gated on vayu_cell_mg=1 / vayu_bio_mg=1) */
	{
		int cell_mg = boot_number("vayu_cell_mg", 0);
		int bio_mg = boot_number("vayu_bio_mg", 0);
		struct stat mst;
		if ((cell_mg != 0 || bio_mg != 0) && stat("/redwood/bin/mgtool", &mst) == 0) {
			printf("\n-- MobileGestalt capabilities (vayu_cell_mg=%d vayu_bio_mg=%d) --\n", cell_mg, bio_mg);
			static const char *const cell_keys[][2] = {
				{ "HasBaseband", "true" },
				{ "cellular-data", "true" },
				{ "telephony", "true" },
				{ "CellularTelephonyCapability", "true" },
				{ "contains-cellular-radio", "true" },
			};
			static const char *const bio_keys[][2] = {
				{ "HasMesa", "true" },
				{ "mesa", "true" },
				{ "touch-id", "true" },
				{ "TouchIDCapability", "true" },
				{ "PearlIDCapability", "false" },
			};
			if (cell_mg != 0) {
				for (unsigned i = 0; i < sizeof(cell_keys) / sizeof(cell_keys[0]); i++) {
					char *const a[] = { "/redwood/bin/mgtool", "setbool", (char *)cell_keys[i][0], (char *)cell_keys[i][1], NULL };
					char *const e[] = { "PATH=/usr/bin:/bin", NULL };
					{
						pid_t mp = fork();
						if (mp == 0) { execve(a[0], a, e); _exit(127); }
						if (mp > 0) { int mst2 = 0; (void)wait4(mp, &mst2, 0, NULL); }
					}
				}
			}
			if (bio_mg != 0) {
				for (unsigned i = 0; i < sizeof(bio_keys) / sizeof(bio_keys[0]); i++) {
					char *const a[] = { "/redwood/bin/mgtool", "setbool", (char *)bio_keys[i][0], (char *)bio_keys[i][1], NULL };
					char *const e[] = { "PATH=/usr/bin:/bin", NULL };
					{
						pid_t mp = fork();
						if (mp == 0) { execve(a[0], a, e); _exit(127); }
						if (mp > 0) { int mst2 = 0; (void)wait4(mp, &mst2, 0, NULL); }
					}
				}
			}
		}
	}
	/* f43_01_init_flash_mg: native MobileGestalt camera-flash BEFORE launchd when vayu_cam_flash=1 && /dev/hakios-torch */
	{
		int cam_flash_mg = boot_number("vayu_cam_flash", 0);
		struct stat fst, mst;
		if (cam_flash_mg != 0 && stat("/dev/hakios-torch", &fst) == 0 && stat("/redwood/bin/mgtool", &mst) == 0) {
			static const char *const flash_keys[][2] = {
				{ "camera-flash", "true" },
				{ "FlashlightCapability", "true" },
			};
			printf("\n-- MobileGestalt flashlight capability (vayu_cam_flash=1, /dev/hakios-torch present) --\n");
			for (unsigned i = 0; i < sizeof(flash_keys) / sizeof(flash_keys[0]); i++) {
				char *const a[] = { "/redwood/bin/mgtool", "setbool", (char *)flash_keys[i][0], (char *)flash_keys[i][1], NULL };
				char *const e[] = { "PATH=/usr/bin:/bin", NULL };
				pid_t mp = fork();
				if (mp == 0) { execve(a[0], a, e); _exit(127); }
				if (mp > 0) { int mst2 = 0; (void)wait4(mp, &mst2, 0, NULL); }
			}
		}
	}
	/* f40 N06: Reversible MobileGestalt WOW unlocks BEFORE launchd starts (ZERO libhakios interpose;
	 * all default 0; AOD NEVER auto-enabled by vayu_wow_gestalt=1; NEVER sets RingerButtonCapability) */
	{
		struct vayu_wow_bootargs wargs;
		struct vayu_wow_plan wplan;
		struct stat wst;

		memset(&wargs, 0, sizeof(wargs));
		wargs.wow_gestalt = boot_number("vayu_wow_gestalt", 0);
		wargs.has_island = (boot_arg("vayu_wow_island") != NULL);
		wargs.wow_island = boot_number("vayu_wow_island", 0);
		wargs.has_stage = (boot_arg("vayu_wow_stage") != NULL);
		wargs.wow_stage = boot_number("vayu_wow_stage", 0);
		wargs.wow_aod = boot_number("vayu_wow_aod", 0);
		wargs.wow_subtype = boot_number("vayu_wow_subtype", 0);
		wargs.wow_reset = boot_number("vayu_wow_reset", 0);
		vayu_wow_plan_build(&wargs, &wplan);

		if (wplan.restore_backup) {
			int src = open(VAYU_WOW_MG_CACHE_BACKUP, O_RDONLY, 0);
			if (src >= 0) {
				int dst = open(VAYU_WOW_MG_CACHE_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
				if (dst >= 0) {
					char rbuf[4096];
					ssize_t rn;
					while ((rn = read(src, rbuf, sizeof(rbuf))) > 0) {
						(void)write(dst, rbuf, (size_t)rn);
					}
					close(dst);
					printf("  wow-gestalt: vayu_wow_reset=1 restored clean MobileGestalt cache\n");
				}
				close(src);
			} else {
				printf("  wow-gestalt: vayu_wow_reset=1: no .sweet-orig backup found\n");
			}
		} else if (wplan.action_count > 0U && vayu_wow_plan_verify(&wplan) &&
		    stat(VAYU_WOW_MGTOOL_PATH, &wst) == 0) {
			printf("\n-- MobileGestalt WOW unlocks (island=%d subtype=%d stage=%d aod=%d) --\n",
			    wplan.island_enabled ? 1 : 0, wplan.subtype,
			    wplan.stage_enabled ? 1 : 0, wplan.aod_enabled ? 1 : 0);
			for (size_t wi = 0U; wi < wplan.action_count; wi++) {
				const struct vayu_wow_action *wa = &wplan.actions[wi];
				if (vayu_wow_key_is_forbidden(wa->key, wa->hash)) {
					continue;
				}
				char *const a[] = { VAYU_WOW_MGTOOL_PATH, (char *)wa->op, (char *)wa->key, (char *)wa->value, NULL };
				char *const e[] = { "PATH=/usr/bin:/bin", NULL };
				pid_t mp = fork();
				if (mp == 0) { execve(a[0], a, e); _exit(127); }
				if (mp > 0) { int mst2 = 0; (void)wait4(mp, &mst2, 0, NULL); }
			}
		}
	}
	/* Permanent LaunchServices deadlock immunity: clean stale .dirty/.error markers from hard reboots
	 * before launchd starts (prevents SpringBoard -> lsd -> iconservicesagent -> lsd circular deadlock). */
	{
		char ls_buf[8192], ls_name[256];
		off_t ls_pos = 0;
		ssize_t ls_n;
		int ls_fd = open("/private/var/mobile/Containers/Data/InternalDaemon", O_RDONLY | O_DIRECTORY, 0);
		int ls_cleaned = 0;
		while (ls_fd >= 0 && (ls_n = getdirentries(ls_fd, ls_buf, sizeof(ls_buf), &ls_pos)) > 0) {
			for (char *dp = ls_buf; dp < ls_buf + ls_n;) {
				struct dirent *de = (struct dirent *)(void *)dp;
				size_t dlen = de->d_namlen;
				if (de->d_reclen == 0) break;
				dp += de->d_reclen;
				if (dlen == 0 || dlen >= sizeof(ls_name) || de->d_name[0] == '.') continue;
				memcpy(ls_name, de->d_name, dlen);
				ls_name[dlen] = 0;
				const char *p1 = join("/private/var/mobile/Containers/Data/InternalDaemon/", ls_name,
				    "/Library/Caches/com.apple.LaunchServices.dirty");
				if (unlink(p1) == 0) {
					ls_cleaned++;
					printf("  lsd: cleared stale %s\n", p1);
				}
				const char *p2 = join("/private/var/mobile/Containers/Data/InternalDaemon/", ls_name,
				    "/Library/Caches/com.apple.LaunchServices.error");
				if (unlink(p2) == 0) {
					ls_cleaned++;
					printf("  lsd: cleared stale %s\n", p2);
				}
			}
		}
		if (ls_fd >= 0) close(ls_fd);
		if (ls_cleaned > 0) printf("  lsd: cleaned %d stale LaunchServices marker(s)\n", ls_cleaned);
	}
	icons_fix();
	jb_prep_start();
	sapd_start();
	run_rc(in_image("/etc/rc"));
	var_hfs_clean_shutdown();
	printf("\n=== init: done ===\n");
	reboot(RB_HALT);
	return failures != 0;
}
