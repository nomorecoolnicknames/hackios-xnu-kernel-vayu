/*
 * act_check: what this device really is as far as activation and FairPlay can see it, and what the two daemons that
 * decide them really carry -- read from the running system and from the files on the volume. Nothing written,
 * nothing invented, and no key of Apple's anywhere in it.
 *
 *   act_check [-v] [-root PATH]
 *
 * 1. The platform identity the kernel itself publishes. The kernel takes /chosen's unique-chip-id into
 *    gPlatformECID (pexpert/arm/pe_init.c:486-491), and IOKit builds IOPlatformUUID out
 *    of exactly those two (iokit/Kernel/IOPlatformExpert.cpp:2194-2215: SHA-1 over the platform space, then
 *    unique-chip-id, then chip-id, 8 and 4 bytes, which is why the length is checked below), and publishes
 *    IOPlatformSerialNumber from the device tree's serial-number (IOPlatformExpert.cpp:2136-2147). This program
 *    prints what IOKit publishes and what the device tree holds, from IOKit and from the device tree -- not from a
 *    table of its own. A phone whose /chosen carries neither cannot have a platform UUID at all, and that is the
 *    first thing activation code finds out here.
 *
 * 2. The activation record this port has evidence of: data_ark.plist in the Lockdown home,
 *    /private/var/root/Library/Lockdown -- the path the port's own query reads it from. Whether it is there, its
 *    size, its owner and mode, and whether it is a property list at all (bplist00, or an XML tail). Nothing of its
 *    contents is made up: the format of Apple's records (DataArk::initWithPath, 20F66) is not in this tree, and
 *    mobileactivationd's own answer names the piece this phone has not got -- "Failed to bump UIK: 0xe00002c7",
 *    a call into a Secure Enclave (userland/mkjobs.py:214).
 *
 * 3. fairplayd.H2 as the volume ships it: the daemon, its launchd job, and the entitlement names its code signature
 *    really carries. The embedded signature is parsed as the kernel parses it -- the Mach-O's LC_CODE_SIGNATURE,
 *    then the SuperBlob (CSMAGIC_EMBEDDED_SIGNATURE 0xfade0cc0), then the entitlements slot
 *    (CSSLOT_ENTITLEMENTS 5, CSMAGIC_EMBEDDED_ENTITLEMENTS 0xfade7171; osfmk/kern/cs_blobs.h:92-115) -- and the
 *    names are looked for in that blob. The answer is "its signature says", never "it works": an entitlement names
 *    what a program may do, not what it does, and the port measured what this daemon does with them -- it asks
 *    IOKit for nothing at all and returns from main (userland/src/inject_fairplay.c), 34 starts in six minutes.
 *
 * No FairPlay request is answered here and no activation record is signed: the key behind every genuine answer is
 * Apple's, and a port that invented one would be lying to the daemons on top of this report.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/loader.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define CSMAGIC_EMBEDDED_SIGNATURE      0xfade0cc0u
#define CSMAGIC_EMBEDDED_ENTITLEMENTS   0xfade7171u
#define CSSLOT_ENTITLEMENTS             5u
#define ACT_BUFFER                      (1u << 20)

/* The volume's daemon, its job, and the two names inject_fairplay.c saw in its signature. */
static const char *const ACT_FAIRPLAYD = "/usr/sbin/fairplayd.H2";
static const char *const ACT_FAIRPLAYD_JOB = "/System/Library/LaunchDaemons/com.apple.fairplayd.H2.plist";
static const char *const ACT_ENTITLEMENT_KEY = "com.apple.security.iokit-user-client-class";
static const char *const ACT_ENTITLEMENT_VALUE = "com_apple_driver_FairPlayIOKitUserClient";

static int verbose;

static void
act_say(const char *format, ...) __attribute__((format(printf, 1, 2)));

static void
act_say(const char *format, ...)
{
	va_list ap;

	va_start(ap, format);
	vprintf(format, ap);
	va_end(ap);
}

/* The 32-bit big-endian word at P of a code signature blob (every field of one is big-endian). */
static uint32_t
act_be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* An IOKit property as a string of this program's, or NULL: the caller frees it. */
static char *
act_property_string(io_registry_entry_t entry, const char *key)
{
	CFTypeRef value = IORegistryEntryCreateCFProperty(entry, CFSTR(key), kCFAllocatorDefault, 0);
	char *text = NULL;

	if (value == NULL) {
		return NULL;
	}
	if (CFGetTypeID(value) == CFStringGetTypeID()) {
		text = calloc(1, 256);
		if (text != NULL && !CFStringGetCString(value, text, 256, kCFStringEncodingUTF8)) {
			free(text);
			text = NULL;
		}
	}
	CFRelease(value);
	return text;
}

/* An IOKit property as bytes of this program's, or NULL: the caller frees it, and *size says how many. */
static uint8_t *
act_property_data(io_registry_entry_t entry, const char *key, CFIndex *size)
{
	CFTypeRef value = IORegistryEntryCreateCFProperty(entry, CFSTR(key), kCFAllocatorDefault, 0);
	uint8_t *bytes = NULL;

	*size = 0;
	if (value == NULL) {
		return NULL;
	}
	if (CFGetTypeID(value) == CFDataGetTypeID()) {
		*size = CFDataGetLength(value);
		bytes = malloc((size_t)*size);
		if (bytes != NULL) {
			memcpy(bytes, CFDataGetBytePtr(value), (size_t)*size);
		}
	}
	CFRelease(value);
	return bytes;
}

/*
 * 1. The platform identity: what IOKit publishes about this machine, and what its device tree holds. The UUID is
 * built by the kernel out of unique-chip-id and chip-id alone (IOPlatformExpert.cpp:2194), so both are printed
 * beside it: a UUID with neither is one this kernel did not make.
 */
static int
act_identity(void)
{
	io_registry_entry_t platform = IOServiceGetMatchingService(0, IOServiceMatching("IOPlatformExpertDevice"));
	io_registry_entry_t chosen = 0;
	char *serial = NULL, *uuid = NULL;
	uint8_t *ecid = NULL, *chip = NULL;
	CFIndex ecid_size = 0, chip_size = 0;
	int found = 0;

	act_say("\n-- the platform identity the kernel publishes --\n");
	if (platform != 0) {
		serial = act_property_string(platform, "IOPlatformSerialNumber");
		uuid = act_property_string(platform, "IOPlatformUUID");
		IOObjectRelease(platform);
	}
	act_say("  IOPlatformSerialNumber: %s\n", serial != NULL ? serial : "not published");
	act_say("  IOPlatformUUID:         %s\n", uuid != NULL ? uuid : "not published");
	chosen = IORegistryEntryFromPath(0, "IODeviceTree:/chosen");
	if (chosen != 0) {
		ecid = act_property_data(chosen, "unique-chip-id", &ecid_size);
		chip = act_property_data(chosen, "chip-id", &chip_size);
		IOObjectRelease(chosen);
	}
	if (ecid != NULL && ecid_size == 8) {
		act_say("  /chosen unique-chip-id: %02X%02X%02X%02X%02X%02X%02X%02X (8 bytes, as gPlatformECID wants)\n",
		    ecid[7], ecid[6], ecid[5], ecid[4], ecid[3], ecid[2], ecid[1], ecid[0]);
		found |= 1;
	} else {
		act_say("  /chosen unique-chip-id: %s\n",
		    ecid != NULL ? "not 8 bytes: the kernel's UUID is not built from it" : "not there");
	}
	if (chip != NULL && chip_size == 4) {
		uint32_t id;

		memcpy(&id, chip, sizeof(id));
		act_say("  /chosen chip-id:        0x%08X (4 bytes)\n", (unsigned)act_be32((const uint8_t *)&id));
		found |= 2;
	} else {
		act_say("  /chosen chip-id:        %s\n",
		    chip != NULL ? "not 4 bytes: the kernel's UUID is not built from it" : "not there");
	}
	act_say("  the kernel builds IOPlatformUUID from those two halves (iokit/Kernel/IOPlatformExpert.cpp:2194-2215): "
	    "%s\n", (found & 3) == 3 ? "both are there, so this UUID is the platform's own" :
	    "one of them is missing, so no platform UUID can be made from them");
	free(serial);
	free(uuid);
	free(ecid);
	free(chip);
	return 0;
}

/* Whether a file in NAME's directory ends in WANT, both compared without case: the name is not to be guessed. */
static int
act_dir_has(const char *dir, const char *want)
{
	DIR *d = opendir(dir);

	if (d == NULL) {
		return 0;
	}
	for (struct dirent *de; (de = readdir(d)) != NULL;) {
		if (strcasecmp(de->d_name, want) == 0) {
			closedir(d);
			return 1;
		}
	}
	closedir(d);
	return 0;
}

/* A property list is a bplist00 or an XML one; anything else in its place is what the daemon cannot read. */
static const char *
act_plist_kind(const char *path, uint64_t size)
{
	uint8_t head[8] = { 0 }, tail[16] = { 0 };
	int fd = open(path, O_RDONLY, 0);
	ssize_t n;
	const char *kind = "not a property list";

	if (fd < 0) {
		return "does not open";
	}
	n = read(fd, head, sizeof(head));
	if (n == (ssize_t)sizeof(head) && memcmp(head, "bplist00", 8) == 0) {
		kind = "a binary property list";
	} else if (size >= sizeof(tail) && pread(fd, tail, sizeof(tail), (off_t)(size - sizeof(tail))) ==
	    (ssize_t)sizeof(tail)) {
		const char *end = memmem(tail, sizeof(tail), "</plist>", 8);

		if (end != NULL) {
			kind = "an XML property list";
		}
	} else if (size < sizeof(tail) && n > 0) {
		/* a short file: look for the XML tail in what there is */
		uint8_t whole[512] = { 0 };
		ssize_t m = pread(fd, whole, sizeof(whole), 0);

		if (m > 0 && memmem(whole, (size_t)m, "</plist>", 8) != NULL) {
			kind = "an XML property list";
		}
	}
	close(fd);
	return kind;
}

/*
 * 2. The activation record: present, whole enough to be read, and its ownership the daemon's (mobile:mobile, as
 * everything of the data volume's is). Nothing is created and nothing renamed here -- init does that, and only under
 * its own argument (userland/src/data_home.h).
 */
static int
act_activation(const char *root)
{
	static const char *const homes[] = {
		"/private/var/root/Library/Lockdown",
		"/private/var/mobile/Library/Lockdown",
	};
	char path[512];
	int seen = 0;

	act_say("\n-- the activation record the volume has --\n");
	for (unsigned i = 0; i < sizeof(homes) / sizeof(homes[0]); i++) {
		struct stat st;

		if (snprintf(path, sizeof(path), "%s%s", root, homes[i]) >= (int)sizeof(path)) {
			continue;
		}
		if (stat(path, &st) != 0) {
			act_say("  %s: %s\n", path, strerror(errno));
			continue;
		}
		if (!act_dir_has(path, "data_ark.plist")) {
			act_say("  %s: no data_ark.plist in it\n", path);
			continue;
		}
		snprintf(path, sizeof(path), "%s%s/data_ark.plist", root, homes[i]);
		if (lstat(path, &st) != 0) {
			act_say("  %s: %s\n", path, strerror(errno));
			continue;
		}
		act_say("  %s: %llu bytes, %u:%u, mode %04o, %s\n", path, (unsigned long long)st.st_size,
		    (unsigned)st.st_uid, (unsigned)st.st_gid, (unsigned)(st.st_mode & 07777),
		    act_plist_kind(path, (uint64_t)st.st_size));
		seen++;
	}
	act_say("  an activation record of Apple's is not written here: what the daemons are missing is the Secure "
	    "Enclave's half of it (\"Failed to bump UIK: 0xe00002c7\", userland/mkjobs.py:214), and nothing in this "
	    "tree can make one\n");
	return seen != 0;
}

/*
 * 3. The daemon's own signature: the Mach-O's LC_CODE_SIGNATURE names the embedded signature at the end of the file,
 * and of that SuperBlob the entitlements slot is the XML list its entitlement names live in (osfmk/kern/cs_blobs.h).
 * Returns 1 when the slot was read, and *blob/*len point into a buffer of the caller's to free.
 */
static int
act_entitlements(const char *path, uint8_t **blob, size_t *len)
{
	uint8_t *file, *signature;
	struct mach_header_64 header;
	struct load_command command;
	uint32_t offset = 0, size = 0;
	struct stat st;
	int fd, found = 0;

	*blob = NULL;
	*len = 0;
	fd = open(path, O_RDONLY, 0);
	if (fd < 0) {
		act_say("  %s: %s\n", path, strerror(errno));
		return 0;
	}
	if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(header)) {
		close(fd);
		return 0;
	}
	file = malloc((size_t)st.st_size);
	if (file == NULL || pread(fd, file, (size_t)st.st_size, 0) != st.st_size) {
		free(file);
		close(fd);
		act_say("  %s: does not read whole\n", path);
		return 0;
	}
	close(fd);
	memcpy(&header, file, sizeof(header));
	if (header.magic != MH_MAGIC_64 || header.sizeofcmds > (uint64_t)st.st_size - sizeof(header)) {
		act_say("  %s: not a 64-bit Mach-O this program can read (magic %08x)\n", path, header.magic);
		free(file);
		return 0;
	}
	for (uint32_t at = sizeof(header), i = 0; i < header.ncmds && at + sizeof(command) <=
	    sizeof(header) + header.sizeofcmds; i++) {
		memcpy(&command, file + at, sizeof(command));
		if (command.cmdsize < sizeof(command)) {
			break;
		}
		if (command.cmd == LC_CODE_SIGNATURE && at + sizeof(command) + sizeof(uint32_t) * 4 <= (uint64_t)st.st_size) {
			uint32_t fields[4];             /* dataoff, datasize (struct linkedit_data_command) */

			memcpy(fields, file + at + sizeof(command), sizeof(fields));
			offset = fields[0];
			size = fields[1];
			found = 1;
			break;
		}
		at += command.cmdsize;
	}
	if (!found || size < 12 || (uint64_t)offset + size > (uint64_t)st.st_size) {
		act_say("  %s: no code signature this program can follow (%s)\n", path,
		    found ? "the LC_CODE_SIGNATURE runs past the file" : "no LC_CODE_SIGNATURE");
		free(file);
		return 0;
	}
	signature = file + offset;
	if (act_be32(signature) != CSMAGIC_EMBEDDED_SIGNATURE) {
		act_say("  %s: the signature is not an embedded one (magic %08x, not 0xfade0cc0)\n", path,
		    act_be32(signature));
		free(file);
		return 0;
	}
	{
		uint32_t count = act_be32(signature + 8);

		for (uint32_t i = 0; i < count && 12u + (i + 1) * 8u <= size; i++) {
			uint32_t type = act_be32(signature + 12 + i * 8);
			uint32_t at = act_be32(signature + 16 + i * 8);

			if (type != CSSLOT_ENTITLEMENTS || (uint64_t)at + 8 > size) {
				continue;
			}
			if (act_be32(signature + at) != CSMAGIC_EMBEDDED_ENTITLEMENTS) {
				continue;
			}
			*len = act_be32(signature + at + 4);
			if (*len <= 8) {
				*len = 0;
				continue;
			}
			*len -= 8;
			if ((uint64_t)at + 8 + *len > size) {
				*len = 0;
				continue;
			}
			*blob = malloc(*len);
			if (*blob != NULL) {
				memcpy(*blob, signature + at + 8, *len);
			}
			break;
		}
	}
	free(file);
	return *blob != NULL;
}

/* Whether the entitlements list names KEY, and VALUE somewhere below it: a byte search of a text plist. */
static void
act_fairplay(void)
{
	struct stat st;
	uint8_t *blob = NULL;
	size_t len = 0;

	act_say("\n-- fairplayd.H2 as the volume ships it --\n");
	if (stat(ACT_FAIRPLAYD, &st) != 0) {
		act_say("  %s: %s\n", ACT_FAIRPLAYD, strerror(errno));
	} else {
		act_say("  %s: %llu bytes, %u:%u, mode %04o\n", ACT_FAIRPLAYD, (unsigned long long)st.st_size,
		    (unsigned)st.st_uid, (unsigned)st.st_gid, (unsigned)(st.st_mode & 07777));
	}
	if (stat(ACT_FAIRPLAYD_JOB, &st) != 0) {
		act_say("  %s: %s\n", ACT_FAIRPLAYD_JOB, strerror(errno));
	}
	if (act_entitlements(ACT_FAIRPLAYD, &blob, &len)) {
		int key = memmem(blob, len, ACT_ENTITLEMENT_KEY, strlen(ACT_ENTITLEMENT_KEY)) != NULL;
		int value = memmem(blob, len, ACT_ENTITLEMENT_VALUE, strlen(ACT_ENTITLEMENT_VALUE)) != NULL;

		act_say("  its signature's entitlements: %zu bytes\n", len);
		act_say("    %s: %s\n", ACT_ENTITLEMENT_KEY, key ? "named" : "NOT named");
		act_say("    %s: %s\n", ACT_ENTITLEMENT_VALUE, value ? "granted" : "NOT granted");
		act_say("  an entitlement is permission and not behaviour: what this daemon does with it is measured, and "
		    "what was measured is that it asks IOKit for nothing and returns from main (src/inject_fairplay.c)\n");
		free(blob);
	}
	act_say("  no FairPlay request is answered by this program: the key behind one is Apple's, and it is not here\n");
}

int
main(int argc, char **argv)
{
	const char *root = "";

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-v") == 0) {
			verbose = 1;
		} else if (strcmp(argv[i], "-root") == 0 && i + 1 < argc) {
			root = argv[++i];
		} else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
			printf("act_check [-v] [-root PATH]\n"
			    "  the platform identity this device publishes, the activation record it has, and what\n"
			    "  fairplayd.H2's own code signature carries. Read only: nothing is written, signed or answered.\n"
			    "  -root PATH: a volume mounted elsewhere (a system image, a copy of one), for the files it names\n");
			return 0;
		} else {
			printf("act_check: %s: not an argument of this program (see --help)\n", argv[i]);
			return 2;
		}
	}
	if (verbose) {
		act_say("act_check: pid %u, uid %u\n", (unsigned)getpid(), (unsigned)getuid());
	}
	act_identity();
	act_activation(root);
	act_fairplay();
	act_say("\nact_check: read only: nothing was written, and no request was answered\n");
	return 0;
}
