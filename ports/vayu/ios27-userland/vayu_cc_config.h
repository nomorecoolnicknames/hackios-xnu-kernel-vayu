/*
 * vayu_cc_config.h: seed Control Center's Screen Recording tile on iOS 16.5 through iOS 27.
 *
 * The built-in Screen Recording circle is a ReplayKit Control Center module.  Whether it is
 * present on page 1 is not a preference: Control Center reads the user's module layout plists.
 * On iOS 16.5 the important file is
 *
 *   /private/var/mobile/Library/ControlCenter/ModuleConfiguration.plist
 *     <dict>
 *       <key>module-identifiers</key>
 *       <array>
 *         <string>com.apple.replaykit.controlcenter.screencapture</string>
 *       </array>
 *     </dict>
 *
 * On iOS 18-27 Control Center reads ModuleConfiguration.plist as well as the newer
 * ModuleConfiguration_v2.plist and DefaultModuleOrder~iphone.plist, plus the saved grid layout in
 * the same directory.  The exact key paths / identifiers this header knows about are:
 *
 *   VAYU_CC_MODULE_CONFIG_PATH          .../ControlCenter/ModuleConfiguration.plist
 *   VAYU_CC_MODULE_CONFIG_V2_PATH       .../ControlCenter/ModuleConfiguration_v2.plist
 *   VAYU_CC_DEFAULT_MODULE_ORDER_PATH   .../ControlCenter/DefaultModuleOrder~iphone.plist
 *   VAYU_CC_MODULE_KEY                  "module-identifiers"   (array of module-ID strings)
 *   VAYU_CC_MODULE_ID                   "com.apple.replaykit.controlcenter.screencapture"
 *   VAYU_CC_MODULE_ID_ALT               "com.apple.ReplayKit.RPControlCenterModule"
 *   VAYU_CC_MODULE_CLASS                "RPControlCenterModuleHQLR"
 *
 * The helper below generates a complete XML plist for an absent/empty file, or patches an XML
 * plist in a caller-provided buffer.  It is deliberately zero-dependency (only <stdbool.h>,
 * <stddef.h>, <string.h>) and does no allocation, so `vayu_preboot` can call it in its early
 * RAM-COW seeding pass: load the existing file (if any), call vayu_cc_module_config_patch(), and
 * write the result back.  Existing module identifiers are preserved byte-for-byte; our string is
 * appended only when it is not already present in the `module-identifiers` array.  Patching an
 * already-patched plist returns VAYU_CC_ALREADY_PRESENT and the same bytes (idempotent).
 *
 * The patcher only rewrites XML plists with a root <dict>.  If the existing file is binary
 * ("bplist00") or malformed it returns an error and writes nothing; the caller can then choose to
 * regenerate a fresh module configuration (vayu_cc_module_config_generate()).
 *
 * What happens when the user taps the tile, so that a failure can be located: SpringBoard's
 * Control Center instantiates the module class named above (RPControlCenterModuleHQLR, a
 * ReplayKit.framework ControlCenter extension), the module calls
 * +[RPScreenRecorder sharedRecorder] and startSystemRecordingWithMicrophoneEnabled:handler:, that
 * reaches /usr/libexec/replayd over the com.apple.replayd Mach service (ReplayKit's client-side
 * half is RPDaemonProxy), replayd runs the 3-2-1 countdown (RPCountdown, the red status-bar pill /
 * Dynamic Island indicator), captures through CARenderServer / FigScreenCaptureController, encodes
 * with VTCompressionSessionCreate + AVAssetWriter and writes a ScreenRecording_*.mp4 into
 * /private/var/mobile/Media/DCIM/100APPLE (or /var/mobile/Library/ReplayKit before the photo
 * library import).
 *
 * replayd is the process that can still say no, and the reasons are all outside this header:
 *   - the device is locked and the recorder was not told to record the lock screen
 *     (SBLockScreenManager's lock state; ReplayKit asks for it before it starts),
 *   - the caller has no screen-capture entitlement (com.apple.private.screen-capture and the
 *     com.apple.ReplayKit.* rights in vayu_screenrec.entitlements),
 *   - no encoder will make a session for the pixel format (the -12912/-12908/-12902 case that
 *     vayu_replay_enc.m fixes, not this header),
 *   - the module is not in the page-1 layout at all -- which is the case this header exists for.
 *
 * IMPORTANT: all of this is a *configuration seed*.  The runtime VideoToolbox encoder registration
 * and the optional SpringBoard/replayd/ReplayKitAngel hooks belong to vayu_replay_enc.m and are
 * gated behind the `vayu_replay_enc=1` boot-arg (default OFF).  This header never enables any hook.
 */
#ifndef VAYU_CC_CONFIG_H
#define VAYU_CC_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#define VAYU_CC_CONTROL_CENTER_DIR		"/private/var/mobile/Library/ControlCenter"
#define VAYU_CC_MODULE_CONFIG_PATH		VAYU_CC_CONTROL_CENTER_DIR "/ModuleConfiguration.plist"
#define VAYU_CC_MODULE_CONFIG_V2_PATH		VAYU_CC_CONTROL_CENTER_DIR "/ModuleConfiguration_v2.plist"
#define VAYU_CC_DEFAULT_MODULE_ORDER_PATH	VAYU_CC_CONTROL_CENTER_DIR "/DefaultModuleOrder~iphone.plist"
#define VAYU_CC_MODULE_KEY			"module-identifiers"
#define VAYU_CC_MODULE_ID			"com.apple.replaykit.controlcenter.screencapture"
#define VAYU_CC_MODULE_ID_ALT			"com.apple.ReplayKit.RPControlCenterModule"
#define VAYU_CC_MODULE_CLASS			"RPControlCenterModuleHQLR"

enum vayu_cc_status {
	VAYU_CC_OK = 0,				/* generated, or inserted into the existing plist */
	VAYU_CC_ALREADY_PRESENT = 1,		/* module already in module-identifiers; unchanged */
	VAYU_CC_ERR_ARGUMENT = -1,		/* NULL/length mismatch or overlapping buffers */
	VAYU_CC_ERR_BUFFER_TOO_SMALL = -2,	/* info.length + 1 bytes are needed */
	VAYU_CC_ERR_MALFORMED = -3		/* binary or XML without the expected root <dict> */
};

struct vayu_cc_patch_info {
	size_t length;		/* required bytes, NOT counting the terminating NUL */
	bool created;		/* generated a fresh plist instead of patching existing */
	bool already_present;	/* module ID was already in module-identifiers */
	bool inserted;		/* the module ID string was inserted */
	bool inserted_key;	/* had to add <key>module-identifiers</key><array> as well */
};

/* ---- small output sink, so every path can report the exact needed size ------------------------- */

struct vayu_cc_sink {
	char *buffer;		/* NULL = size query only */
	size_t capacity;	/* includes space for the terminating NUL */
	size_t length;		/* bytes emitted so far (excluding NUL) */
	bool too_small;
};

static inline void
vayu_cc_write(struct vayu_cc_sink *sink, const char *data, size_t length)
{
	if (length == 0) {
		return;
	}
	if (sink->buffer != NULL && !sink->too_small) {
		if (sink->capacity == 0 || sink->length >= sink->capacity ||
		    length > (sink->capacity - 1) - sink->length) {
			sink->too_small = true;
		} else {
			memcpy(sink->buffer + sink->length, data, length);
		}
	}
	sink->length += length;
}

static inline void
vayu_cc_write_text(struct vayu_cc_sink *sink, const char *text)
{
	vayu_cc_write(sink, text, strlen(text));
}

static inline int
vayu_cc_sink_finish(struct vayu_cc_sink *sink, struct vayu_cc_patch_info *info,
    int success_status)
{
	info->length = sink->length;
	if (sink->buffer == NULL) {
		return VAYU_CC_OK;		/* size query */
	}
	if (sink->too_small || sink->length >= sink->capacity) {
		if (sink->capacity > 0) {
			sink->buffer[0] = '\0';
		}
		return VAYU_CC_ERR_BUFFER_TOO_SMALL;
	}
	sink->buffer[sink->length] = '\0';
	return success_status;
}

/* ---- XML scanner (comments, PIs, CDATA and quoted attributes are skipped safely) -------------- */

struct vayu_cc_tag {
	size_t start;		/* '<' */
	size_t name_start;	/* first character of the name */
	size_t name_length;
	size_t open_end;	/* just past '>' */
	bool closing;		/* </name> */
	bool self_closing;	/* <name/> */
};

static inline bool
vayu_cc_is_space(char c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

static inline bool
vayu_cc_is_name_char(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
	    (c >= '0' && c <= '9') || c == '_' || c == '-' || c == ':' || c == '.';
}

/* Find the next real tag at or after *position. */
static inline bool
vayu_cc_next_tag(const char *text, size_t length, size_t *position, struct vayu_cc_tag *tag)
{
	size_t i = *position;

	while (i < length) {
		size_t j, k, m;
		bool closing, self_closing;
		char quote;

		if (text[i] != '<') {
			i++;
			continue;
		}
		if (i + 4 <= length && memcmp(text + i, "<!--", 4) == 0) {
			for (j = i + 4; j + 3 <= length; j++) {
				if (memcmp(text + j, "-->", 3) == 0) {
					break;
				}
			}
			if (j + 3 > length) {
				return false;
			}
			i = j + 3;
			continue;
		}
		if (i + 9 <= length && memcmp(text + i, "<![CDATA[", 9) == 0) {
			for (j = i + 9; j + 3 <= length; j++) {
				if (memcmp(text + j, "]]>", 3) == 0) {
					break;
				}
			}
			if (j + 3 > length) {
				return false;
			}
			i = j + 3;
			continue;
		}
		if (i + 2 <= length && text[i + 1] == '?') {
			for (j = i + 2; j + 2 <= length; j++) {
				if (text[j] == '?' && text[j + 1] == '>') {
					break;
				}
			}
			if (j + 2 > length) {
				return false;
			}
			i = j + 2;
			continue;
		}
		if (i + 2 <= length && text[i + 1] == '!') {
			for (j = i + 2; j < length; j++) {
				if (text[j] == '>') {
					break;
				}
			}
			if (j >= length) {
				return false;
			}
			i = j + 1;
			continue;
		}
		if (i + 2 >= length) {
			return false;
		}
		j = i + 1;
		closing = false;
		if (text[j] == '/') {
			closing = true;
			j++;
		}
		k = j;
		while (k < length && vayu_cc_is_name_char(text[k])) {
			k++;
		}
		if (k == j) {
			i++;
			continue;		/* lone '<' in text: not a tag */
		}
		quote = '\0';
		m = k;
		while (m < length) {
			char c = text[m];

			if (quote != '\0') {
				if (c == quote) {
					quote = '\0';
				}
			} else if (c == '"' || c == '\'') {
				quote = c;
			} else if (c == '>') {
				break;
			}
			m++;
		}
		if (m >= length) {
			return false;		/* unterminated tag */
		}
		self_closing = false;
		if (!closing) {
			size_t e = m;

			while (e > k && vayu_cc_is_space(text[e - 1])) {
				e--;
			}
			if (e > k && text[e - 1] == '/') {
				self_closing = true;
			}
		}
		tag->start = i;
		tag->name_start = j;
		tag->name_length = k - j;
		tag->open_end = m + 1;
		tag->closing = closing;
		tag->self_closing = self_closing;
		*position = m + 1;
		return true;
	}
	return false;
}

static inline bool
vayu_cc_tag_is(const char *text, const struct vayu_cc_tag *tag, const char *name)
{
	size_t length = strlen(name);

	return tag->name_length == length &&
	    memcmp(text + tag->name_start, name, length) == 0;
}

static inline size_t
vayu_cc_trim_left(const char *text, size_t begin, size_t end)
{
	while (begin < end && vayu_cc_is_space(text[begin])) {
		begin++;
	}
	return begin;
}

static inline size_t
vayu_cc_trim_right(const char *text, size_t begin, size_t end)
{
	while (end > begin && vayu_cc_is_space(text[end - 1])) {
		end--;
	}
	return end;
}

/*
 * The indentation before a tag on its line.  True when [line_start, tag_start) is all spaces/tabs
 * (so formatting around the insertion point can be preserved).
 */
static inline bool
vayu_cc_line_indent(const char *text, size_t tag_start, size_t *indent_start, size_t *indent_len)
{
	size_t line_start = tag_start;
	size_t i;

	while (line_start > 0 && text[line_start - 1] != '\n') {
		line_start--;
	}
	for (i = line_start; i < tag_start; i++) {
		if (text[i] != ' ' && text[i] != '\t') {
			return false;
		}
	}
	*indent_start = line_start;
	*indent_len = tag_start - line_start;
	return true;
}

/* one level deeper than INDENT: a tab if the file uses tabs (or has no indent), else two spaces */
static inline void
vayu_cc_write_child_indent(struct vayu_cc_sink *sink, const char *text, size_t start, size_t length)
{
	size_t i;
	bool has_tab = false, has_space = false;

	for (i = 0; i < length; i++) {
		if (text[start + i] == '\t') {
			has_tab = true;
		} else {
			has_space = true;
		}
	}
	if (has_tab || !has_space) {
		vayu_cc_write_text(sink, "\t");
	} else {
		vayu_cc_write_text(sink, "  ");
	}
}

/* ---- the plist patch itself -------------------------------------------------------------------- */

static inline void
vayu_cc_info_clear(struct vayu_cc_patch_info *info)
{
	if (info != NULL) {
		memset(info, 0, sizeof(*info));
	}
}

/*
 * Patch `existing[0..existing_length)` (XML plist) into `out` (capacity `out_capacity`, including
 * the terminating NUL).  `out` and `existing` must not overlap.  Pass existing == NULL (or an empty
 * / whitespace-only file) to generate a fresh plist.
 *
 * Returns:
 *   VAYU_CC_OK                   generated or inserted; info->inserted is true
 *   VAYU_CC_ALREADY_PRESENT      already in module-identifiers; output is a byte copy, inserted false
 *   VAYU_CC_ERR_BUFFER_TOO_SMALL info->length + 1 is needed; out[0] is NUL if out_capacity > 0
 *   VAYU_CC_ERR_ARGUMENT         NULL with a non-zero length, or overlapping buffers
 *   VAYU_CC_ERR_MALFORMED        binary ("bplist"), XML without a root <dict>, unterminated tags,
 *                                or `module-identifiers` whose value is not an <array>
 *
 * If `out == NULL` the function returns VAYU_CC_OK and just reports info->length (size query).
 * `out_capacity` always includes the terminating NUL.
 */
static inline int
vayu_cc_module_config_patch(const char *existing, size_t existing_length, char *out,
    size_t out_capacity, struct vayu_cc_patch_info *info)
{
	static const char generated[] =
	    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
	    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
	    "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
	    "<plist version=\"1.0\">\n"
	    "<dict>\n"
	    "\t<key>" VAYU_CC_MODULE_KEY "</key>\n"
	    "\t<array>\n"
	    "\t\t<string>" VAYU_CC_MODULE_ID "</string>\n"
	    "\t</array>\n"
	    "</dict>\n"
	    "</plist>\n";
	struct vayu_cc_sink sink;
	struct vayu_cc_patch_info local_info;
	size_t module_key_length = sizeof(VAYU_CC_MODULE_KEY) - 1;
	size_t module_id_length = sizeof(VAYU_CC_MODULE_ID) - 1;
	bool blank = true;
	size_t i;

	if (info == NULL) {
		info = &local_info;
	}
	vayu_cc_info_clear(info);
	if (existing == NULL && existing_length != 0) {
		return VAYU_CC_ERR_ARGUMENT;
	}
	if (out != NULL && out == existing) {
		return VAYU_CC_ERR_ARGUMENT;
	}
	memset(&sink, 0, sizeof(sink));
	sink.buffer = out;
	sink.capacity = out_capacity;

	/* no file / empty / whitespace-only: generate the minimal valid module configuration */
	for (i = 0; existing != NULL && i < existing_length; i++) {
		if (!vayu_cc_is_space(existing[i])) {
			blank = false;
			break;
		}
	}
	if (existing == NULL || existing_length == 0 || blank) {
		sink.length = 0;
		vayu_cc_write(&sink, generated, sizeof(generated) - 1);
		info->created = true;
		info->inserted = true;
		info->inserted_key = true;
		info->already_present = false;
		return vayu_cc_sink_finish(&sink, info, VAYU_CC_OK);
	}
	if (existing_length >= 6 && memcmp(existing, "bplist", 6) == 0) {
		return VAYU_CC_ERR_MALFORMED;
	}

	/* pass 1: root <dict> and its matching </dict> */
	{
		struct vayu_cc_tag root_open, root_close, tag;
		size_t scan = 0;
		int depth = 0;
		bool have_open = false, have_close = false;

		memset(&root_open, 0, sizeof(root_open));
		memset(&root_close, 0, sizeof(root_close));
		while (vayu_cc_next_tag(existing, existing_length, &scan, &tag)) {
			if (!have_open) {
				if (!tag.closing && !tag.self_closing &&
				    vayu_cc_tag_is(existing, &tag, "dict")) {
					root_open = tag;
					have_open = true;
					depth = 1;
				}
				continue;
			}
			if (vayu_cc_tag_is(existing, &tag, "dict")) {
				if (tag.closing) {
					if (depth > 0) {
						depth--;
					}
					if (depth == 0) {
						root_close = tag;
						have_close = true;
						break;
					}
				} else if (!tag.self_closing) {
					depth++;
				}
			}
		}
		if (!have_open || !have_close || root_close.start < root_open.open_end) {
			return VAYU_CC_ERR_MALFORMED;
		}

		/* pass 2: find a top-level <key>module-identifiers</key> and its value tag */
		{
			struct vayu_cc_tag value_tag;
			size_t scan2 = root_open.open_end;
			int level = 0;
			bool have_value = false;

			memset(&value_tag, 0, sizeof(value_tag));
			while (scan2 < root_close.start &&
			    vayu_cc_next_tag(existing, root_close.start, &scan2, &tag)) {
				if (tag.closing) {
					/* only a container's own close leaves it: a
					 * </string>, </key>, </integer>... would
					 * otherwise lift the level out of a nested
					 * <dict> and make a nested module-identifiers
					 * look like the root one */
					if ((vayu_cc_tag_is(existing, &tag, "array") ||
					    vayu_cc_tag_is(existing, &tag, "dict")) &&
					    level > 0) {
						level--;
					}
					continue;
				}
				if (vayu_cc_tag_is(existing, &tag, "array") ||
				    vayu_cc_tag_is(existing, &tag, "dict")) {
					if (!tag.self_closing) {
						level++;
					}
					continue;
				}
				if (level == 0 && !tag.self_closing &&
				    vayu_cc_tag_is(existing, &tag, "key")) {
					struct vayu_cc_tag key_close;
					size_t after_key = tag.open_end;
					size_t begin, end;

					if (!vayu_cc_next_tag(existing, root_close.start,
					    &after_key, &key_close)) {
						break;
					}
					if (!key_close.closing ||
					    !vayu_cc_tag_is(existing, &key_close, "key")) {
						scan2 = after_key;
						continue;
					}
					begin = vayu_cc_trim_left(existing, tag.open_end,
					    key_close.start);
					end = vayu_cc_trim_right(existing, begin, key_close.start);
					if (end - begin == module_key_length &&
					    memcmp(existing + begin, VAYU_CC_MODULE_KEY,
					    module_key_length) == 0) {
						/* value tag follows the key */
						if (!vayu_cc_next_tag(existing, root_close.start,
						    &after_key, &value_tag)) {
							return VAYU_CC_ERR_MALFORMED;
						}
						if (value_tag.closing ||
						    !vayu_cc_tag_is(existing, &value_tag, "array")) {
							return VAYU_CC_ERR_MALFORMED;
						}
						have_value = true;
						break;
					}
					scan2 = after_key;
				}
			}

			if (have_value && value_tag.self_closing) {
				/* <array/>: replace with a one-element array in place */
				vayu_cc_write(&sink, existing, value_tag.start);
				vayu_cc_write_text(&sink, "<array><string>");
				vayu_cc_write_text(&sink, VAYU_CC_MODULE_ID);
				vayu_cc_write_text(&sink, "</string></array>");
				vayu_cc_write(&sink, existing + value_tag.open_end,
				    existing_length - value_tag.open_end);
				info->inserted = true;
				return vayu_cc_sink_finish(&sink, info, VAYU_CC_OK);
			}
			if (have_value) {
				struct vayu_cc_tag close_array, string_tag;
				size_t scan3 = value_tag.open_end;
				size_t array_end = 0;
				int array_depth = 1;
				bool closed = false, present = false;

				while (scan3 < root_close.start &&
				    vayu_cc_next_tag(existing, root_close.start, &scan3,
				    &tag)) {
					if (!tag.closing && vayu_cc_tag_is(existing, &tag,
					    "array")) {
						if (!tag.self_closing) {
							array_depth++;
						}
					} else if (tag.closing && vayu_cc_tag_is(existing,
					    &tag, "array")) {
						array_depth--;
						if (array_depth == 0) {
							close_array = tag;
							array_end = tag.start;
							closed = true;
							break;
						}
					}
				}
				if (!closed || array_end < value_tag.open_end) {
					return VAYU_CC_ERR_MALFORMED;
				}

				/* is our module string already one of this array's <string> values? */
				scan3 = value_tag.open_end;
				while (scan3 < array_end &&
				    vayu_cc_next_tag(existing, array_end, &scan3,
				    &string_tag)) {
					if (!string_tag.closing &&
					    !string_tag.self_closing &&
					    vayu_cc_tag_is(existing, &string_tag,
					    "string")) {
						struct vayu_cc_tag string_close;
						size_t after_string = string_tag.open_end;
						size_t begin, end;

						if (!vayu_cc_next_tag(existing, array_end,
						    &after_string, &string_close)) {
							break;
						}
						if (string_close.closing &&
						    vayu_cc_tag_is(existing, &string_close,
						    "string")) {
							begin = vayu_cc_trim_left(existing,
							    string_tag.open_end,
							    string_close.start);
							end = vayu_cc_trim_right(existing,
							    begin, string_close.start);
							if (end - begin ==
							    module_id_length &&
							    memcmp(existing + begin,
							    VAYU_CC_MODULE_ID,
							    module_id_length) == 0) {
								present = true;
								break;
							}
						}
						scan3 = after_string;
					}
				}
				if (present) {
					vayu_cc_write(&sink, existing, existing_length);
					info->already_present = true;
					return vayu_cc_sink_finish(&sink, info,
					    VAYU_CC_ALREADY_PRESENT);
				}

				/* insert before the matching </array>, keeping the layout readable */
				vayu_cc_write(&sink, existing, close_array.start);
				{
					size_t indent_start = 0, indent_len = 0;

					if (vayu_cc_line_indent(existing,
					    close_array.start, &indent_start,
					    &indent_len)) {
						vayu_cc_write_child_indent(&sink,
						    existing, indent_start, indent_len);
						vayu_cc_write_text(&sink, "<string>");
						vayu_cc_write_text(&sink,
						    VAYU_CC_MODULE_ID);
						vayu_cc_write_text(&sink,
						    "</string>\n");
						vayu_cc_write(&sink,
						    existing + indent_start, indent_len);
					} else {
						vayu_cc_write_text(&sink, "<string>");
						vayu_cc_write_text(&sink,
						    VAYU_CC_MODULE_ID);
						vayu_cc_write_text(&sink, "</string>");
					}
				}
				vayu_cc_write(&sink, existing + close_array.start,
				    existing_length - close_array.start);
				info->inserted = true;
				return vayu_cc_sink_finish(&sink, info, VAYU_CC_OK);
			}

			/* no module-identifiers key: add key + array at the end of root <dict> */
			vayu_cc_write(&sink, existing, root_close.start);
			{
				size_t indent_start = 0, indent_len = 0;

				if (vayu_cc_line_indent(existing, root_close.start,
				    &indent_start, &indent_len)) {
					vayu_cc_write_child_indent(&sink, existing,
					    indent_start, indent_len);
					vayu_cc_write_text(&sink, "<key>");
					vayu_cc_write_text(&sink, VAYU_CC_MODULE_KEY);
					vayu_cc_write_text(&sink, "</key>\n");
					vayu_cc_write(&sink, existing + indent_start,
					    indent_len);
					vayu_cc_write_child_indent(&sink, existing,
					    indent_start, indent_len);
					vayu_cc_write_text(&sink, "<array>\n");
					vayu_cc_write(&sink, existing + indent_start,
					    indent_len);
					vayu_cc_write_child_indent(&sink, existing,
					    indent_start, indent_len);
					vayu_cc_write_child_indent(&sink, existing,
					    indent_start, indent_len);
					vayu_cc_write_text(&sink, "<string>");
					vayu_cc_write_text(&sink, VAYU_CC_MODULE_ID);
					vayu_cc_write_text(&sink, "</string>\n");
					vayu_cc_write(&sink, existing + indent_start,
					    indent_len);
					vayu_cc_write_child_indent(&sink, existing,
					    indent_start, indent_len);
					vayu_cc_write_text(&sink, "</array>\n");
					vayu_cc_write(&sink, existing + indent_start,
					    indent_len);
				} else {
					vayu_cc_write_text(&sink, "<key>");
					vayu_cc_write_text(&sink, VAYU_CC_MODULE_KEY);
					vayu_cc_write_text(&sink, "</key><array><string>");
					vayu_cc_write_text(&sink, VAYU_CC_MODULE_ID);
					vayu_cc_write_text(&sink, "</string></array>");
				}
			}
			vayu_cc_write(&sink, existing + root_close.start,
			    existing_length - root_close.start);
			info->inserted = true;
			info->inserted_key = true;
			return vayu_cc_sink_finish(&sink, info, VAYU_CC_OK);
		}
	}
}

/* Convenience wrapper: generate a complete fresh ModuleConfiguration.plist (no existing file). */
static inline int
vayu_cc_module_config_generate(char *out, size_t out_capacity, struct vayu_cc_patch_info *info)
{
	return vayu_cc_module_config_patch(NULL, 0, out, out_capacity, info);
}

/*
 * Cheap check for callers that only want to know whether a buffer already mentions the module ID
 * as a <string> value (used by vayu_screenrec --cc-probe).  Not a full parser.
 */
static inline bool
vayu_cc_plist_mentions_module(const char *xml, size_t length)
{
	static const char id_tag[] = "<string>" VAYU_CC_MODULE_ID "</string>";
	size_t tag_length = sizeof(id_tag) - 1;
	size_t i;

	if (xml == NULL || length < tag_length) {
		return false;
	}
	for (i = 0; i + tag_length <= length; i++) {
		if (xml[i] == '<' && memcmp(xml + i, id_tag, tag_length) == 0) {
			return true;
		}
	}
	return false;
}

#endif /* VAYU_CC_CONFIG_H */
