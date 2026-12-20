/*
 * vayu_airdrop_plist.h -- Pure-C XML LaunchDaemon plist sanitizer for HakiOS iOS 16.5 AirDrop.
 *
 * Used by init.c (behind opt-in `vayu_sharingd_fix=1` / `vayu_airdrop_f38=1`) before execve(launchd)
 * to prepare a tiny bindfs MNT_UNION overlay over /System/Library/LaunchDaemons fixing two live bugs:
 *   1. sharingd vs rapportd EPERM:
 *        Service "com.apple.sharingd" tried to register for endpoint
 *        "com.apple.private.alloy.nearby-idswake" already registered by owner: com.apple.rapportd
 *      -> strip duplicate "com.apple.private.alloy.nearby-idswake" from com.apple.rapportd.plist
 *         and ensure com.apple.sharingd.plist owns it in MachServices.
 *   2. mDNSResponder idle/pressured termination ("Client mDNSResponder terminated, cleanup state"):
 *      -> restore KeepAlive=<true/>, set EnablePressuredExit=<false/>, remove EnableTransactions,
 *         and set ThrottleInterval=<integer>2</integer> in com.apple.mDNSResponder.reloaded.plist
 *         so Bonjour _airdrop._tcp on awdl0 stays alive continuously.
 *
 * Pure C11 with zero dynamic allocations and zero Apple SDK dependencies (shared with host tests).
 * Refuses binary plists ("bplist00") cleanly without corruption.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _VAYU_AIRDROP_PLIST_H_
#define _VAYU_AIRDROP_PLIST_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#if !defined(MINI_H)
#include <string.h>
#endif

static inline bool
vayu_pl_is_space(char c)
{
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static inline bool
vayu_pl_is_xml(const char *buf, size_t len)
{
	if (buf == NULL || len < 16U) {
		return false;
	}
	if (len >= 8U && memcmp(buf, "bplist00", 8) == 0) {
		return false;
	}
	for (size_t i = 0; i + 6U <= len; i++) {
		if (memcmp(buf + i, "<dict>", 6) == 0) {
			return true;
		}
	}
	return false;
}

static inline bool
vayu_pl_tag_at(const char *s, size_t len, size_t at, const char *name, size_t nlen, bool close)
{
	if (at >= len || s[at] != '<') return false;
	at++;
	if (close) {
		if (at >= len || s[at] != '/') return false;
		at++;
	}
	if (at + nlen >= len || memcmp(s + at, name, nlen) != 0) return false;
	at += nlen;
	return s[at] == '>' || s[at] == '/' || vayu_pl_is_space(s[at]);
}

/* Return index just past the XML element starting at `at`, or 0 on malformed input. */
static inline size_t
vayu_pl_elem_end(const char *s, size_t len, size_t at)
{
	size_t nstart, nend, gt, q;

	if (at + 2U >= len || s[at] != '<' || s[at + 1U] == '/') {
		return 0U;
	}
	if (at + 4U <= len && memcmp(s + at, "<!--", 4) == 0) {
		for (q = at + 4U; q + 3U <= len; q++) {
			if (memcmp(s + q, "-->", 3) == 0) return q + 3U;
		}
		return 0U;
	}
	nstart = at + 1U;
	nend = nstart;
	while (nend < len && s[nend] != '>' && s[nend] != '/' && !vayu_pl_is_space(s[nend])) {
		nend++;
	}
	if (nend == nstart) return 0U;
	gt = nend;
	while (gt < len && s[gt] != '>') {
		gt++;
	}
	if (gt >= len) return 0U;
	if (s[gt - 1U] == '/') {
		return gt + 1U; /* self-closing: <true/>, <false/>, <dict/> */
	}
	size_t nlen = nend - nstart;
	int depth = 1;
	for (q = gt + 1U; q < len; q++) {
		if (s[q] != '<') continue;
		if (vayu_pl_tag_at(s, len, q, s + nstart, nlen, true)) {
			if (--depth == 0) {
				while (q < len && s[q] != '>') q++;
				return q < len ? q + 1U : 0U;
			}
		} else if (vayu_pl_tag_at(s, len, q, s + nstart, nlen, false)) {
			/* Ignore nested self-closing tag of same name */
			size_t g2 = q + 1U;
			while (g2 < len && s[g2] != '>') g2++;
			if (g2 < len && s[g2 - 1U] != '/') {
				depth++;
			}
		}
	}
	return 0U;
}

/* Locate `<key>key_name</key>` followed by its value element inside `s[start..limit]`. */
static inline bool
vayu_pl_find_key_in(const char *s, size_t start, size_t limit, const char *key_name,
    size_t *entry_from, size_t *val_from, size_t *val_to)
{
	size_t klen = strlen(key_name);
	size_t i = start;

	while (i < limit) {
		if (s[i] == '<' && vayu_pl_tag_at(s, limit, i, "key", 3U, false)) {
			size_t gt = i + 4U;
			while (gt < limit && s[gt] != '>') gt++;
			if (gt >= limit) return false;
			size_t text_start = gt + 1U;
			size_t close = text_start + klen;
			if (close + 6U <= limit &&
			    memcmp(s + text_start, key_name, klen) == 0 &&
			    memcmp(s + close, "</key>", 6) == 0) {
				size_t after = close + 6U;
				while (after < limit && vayu_pl_is_space(s[after])) after++;
				size_t vend = vayu_pl_elem_end(s, limit, after);
				if (vend == 0U || vend > limit) return false;
				size_t line_start = i;
				while (line_start > start && (s[line_start - 1U] == ' ' || s[line_start - 1U] == '\t')) {
					line_start--;
				}
				size_t entry_end = vend;
				if (entry_end < limit && s[entry_end] == '\r') entry_end++;
				if (entry_end < limit && s[entry_end] == '\n') entry_end++;
				if (entry_from != NULL) *entry_from = line_start;
				if (val_from != NULL) *val_from = after;
				if (val_to != NULL) *val_to = entry_end;
				return true;
			}
		}
		i++;
	}
	return false;
}

/*
 * Remove `<key>key_name</key>` and its value element from an XML plist.
 * Returns new length (unchanged if key absent), or 0 on error/overflow.
 */
static inline size_t
vayu_plist_remove_dict_key(const char *in, size_t in_len, const char *key_name,
    char *out, size_t out_cap, bool *changed_out)
{
	size_t from = 0U, vfrom = 0U, to = 0U;

	if (changed_out != NULL) *changed_out = false;
	if (!vayu_pl_is_xml(in, in_len) || out == NULL || in_len >= out_cap) {
		return 0U;
	}
	if (!vayu_pl_find_key_in(in, 0U, in_len, key_name, &from, &vfrom, &to)) {
		memcpy(out, in, in_len);
		out[in_len] = '\0';
		return in_len;
	}
	size_t tail = in_len - to;
	if (from + tail >= out_cap) {
		return 0U;
	}
	memcpy(out, in, from);
	memcpy(out + from, in + to, tail);
	out[from + tail] = '\0';
	if (changed_out != NULL) *changed_out = true;
	return from + tail;
}

/*
 * f39 M08 Fix 7: Locate `<key>key_name</key>` strictly at root `<dict>` depth (dict_depth == 1),
 * ignoring nested `<dict>` elements (dict_depth >= 2) and XML comments, and report root `</dict>`.
 */
static inline bool
vayu_pl_find_root_key(const char *s, size_t len, const char *key_name,
    size_t *entry_from, size_t *val_from, size_t *val_to, size_t *root_close_out)
{
	size_t klen = strlen(key_name);
	size_t i = 0U;
	int dict_depth = 0;
	bool found_root = false;

	if (root_close_out != NULL) *root_close_out = 0U;
	while (i < len) {
		if (s[i] != '<') {
			i++;
			continue;
		}
		if (i + 4U <= len && memcmp(s + i, "<!--", 4) == 0) {
			size_t cend = vayu_pl_elem_end(s, len, i);
			if (cend == 0U) return false;
			i = cend;
			continue;
		}
		if (vayu_pl_tag_at(s, len, i, "dict", 4U, false)) {
			size_t gt = i + 5U;
			while (gt < len && s[gt] != '>') gt++;
			if (gt >= len) return false;
			if (s[gt - 1U] != '/') {
				dict_depth++;
				found_root = true;
			}
			i = gt + 1U;
			continue;
		}
		if (vayu_pl_tag_at(s, len, i, "dict", 4U, true)) {
			size_t gt = i + 6U;
			while (gt < len && s[gt] != '>') gt++;
			if (gt >= len) return false;
			if (dict_depth == 1) {
				if (root_close_out != NULL) *root_close_out = i;
				return false;
			}
			if (dict_depth > 1) dict_depth--;
			i = gt + 1U;
			continue;
		}
		if (found_root && dict_depth == 1 && vayu_pl_tag_at(s, len, i, "key", 3U, false)) {
			size_t gt = i + 4U;
			while (gt < len && s[gt] != '>') gt++;
			if (gt >= len) return false;
			size_t text_start = gt + 1U;
			size_t close = text_start + klen;
			if (close + 6U <= len &&
			    memcmp(s + text_start, key_name, klen) == 0 &&
			    memcmp(s + close, "</key>", 6) == 0) {
				size_t after = close + 6U;
				while (after < len && vayu_pl_is_space(s[after])) after++;
				size_t vend = vayu_pl_elem_end(s, len, after);
				if (vend == 0U || vend > len) return false;
				size_t line_start = i;
				while (line_start > 0U && (s[line_start - 1U] == ' ' || s[line_start - 1U] == '\t')) {
					line_start--;
				}
				size_t entry_end = vend;
				if (entry_end < len && s[entry_end] == '\r') entry_end++;
				if (entry_end < len && s[entry_end] == '\n') entry_end++;
				if (entry_from != NULL) *entry_from = line_start;
				if (val_from != NULL) *val_from = after;
				if (val_to != NULL) *val_to = entry_end;
				return true;
			}
			i = gt + 1U;
			continue;
		}
		i++;
	}
	return false;
}

/*
 * Replace or insert a top-level `<key>key_name</key>\n\t<value_xml>` inside the root `<dict>`.
 * Tracks `<dict>` nesting depth so nested keys with identical names are never clobbered.
 * Returns new length, or 0 on error/overflow.
 */
static inline size_t
vayu_plist_set_root_key(const char *in, size_t in_len, const char *key_name, const char *value_xml,
    char *out, size_t out_cap, bool *changed_out)
{
	size_t from = 0U, vfrom = 0U, to = 0U, close_dict = 0U;
	size_t klen = strlen(key_name), vlen = strlen(value_xml);

	if (changed_out != NULL) *changed_out = false;
	if (!vayu_pl_is_xml(in, in_len) || out == NULL || in_len >= out_cap) {
		return 0U;
	}
	if (vayu_pl_find_root_key(in, in_len, key_name, &from, &vfrom, &to, &close_dict)) {
		size_t vend = vayu_pl_elem_end(in, in_len, vfrom);
		if (vend == 0U) return 0U;
		if (vend - vfrom == vlen && memcmp(in + vfrom, value_xml, vlen) == 0) {
			memcpy(out, in, in_len);
			out[in_len] = '\0';
			return in_len;
		}
		size_t new_len = vfrom + vlen + (in_len - vend);
		if (new_len >= out_cap) return 0U;
		memcpy(out, in, vfrom);
		memcpy(out + vfrom, value_xml, vlen);
		memcpy(out + vfrom + vlen, in + vend, in_len - vend);
		out[new_len] = '\0';
		if (changed_out != NULL) *changed_out = true;
		return new_len;
	}

	if (close_dict == 0U) return 0U;

	/* "\t<key>" + key_name + "</key>\n\t" + value_xml + "\n" */
	size_t ins_len = 6U + klen + 8U + vlen + 1U;
	if (in_len + ins_len >= out_cap) return 0U;
	size_t pos = 0U;
	memcpy(out + pos, in, close_dict); pos += close_dict;
	memcpy(out + pos, "\t<key>", 6U); pos += 6U;
	memcpy(out + pos, key_name, klen); pos += klen;
	memcpy(out + pos, "</key>\n\t", 8U); pos += 8U;
	memcpy(out + pos, value_xml, vlen); pos += vlen;
	out[pos++] = '\n';
	memcpy(out + pos, in + close_dict, in_len - close_dict);
	pos += in_len - close_dict;
	out[pos] = '\0';
	if (changed_out != NULL) *changed_out = true;
	return pos;
}

/*
 * Ensure `<key>svc_name</key><true/>` exists inside `<key>MachServices</key><dict>...</dict>`.
 * If MachServices is absent, creates it in the root dict. Idempotent.
 */
static inline size_t
vayu_plist_ensure_mach_service(const char *in, size_t in_len, const char *svc_name,
    char *out, size_t out_cap, bool *changed_out)
{
	size_t from = 0U, vfrom = 0U, to = 0U;
	size_t slen = strlen(svc_name);

	if (changed_out != NULL) *changed_out = false;
	if (!vayu_pl_is_xml(in, in_len) || out == NULL || in_len >= out_cap) {
		return 0U;
	}
	if (!vayu_pl_find_key_in(in, 0U, in_len, "MachServices", &from, &vfrom, &to)) {
		char block[320];
		if (slen + 64U >= sizeof(block)) return 0U;
		size_t p = 0U;
		memcpy(block + p, "<dict>\n\t\t<key>", 14U); p += 14U;
		memcpy(block + p, svc_name, slen); p += slen;
		memcpy(block + p, "</key>\n\t\t<true/>\n\t</dict>", 25U); p += 25U;
		block[p] = '\0';
		return vayu_plist_set_root_key(in, in_len, "MachServices", block, out, out_cap, changed_out);
	}
	size_t dict_end = vayu_pl_elem_end(in, in_len, vfrom);
	if (dict_end == 0U || dict_end < 7U || memcmp(in + dict_end - 7U, "</dict>", 7) != 0) {
		return 0U;
	}
	/* Already present inside MachServices? */
	if (vayu_pl_find_key_in(in, vfrom, dict_end, svc_name, NULL, NULL, NULL)) {
		memcpy(out, in, in_len);
		out[in_len] = '\0';
		return in_len;
	}
	/* Insert right before MachServices' closing `</dict>` */
	size_t ins_at = dict_end - 7U;
	/* "\t\t<key>" + svc_name + "</key>\n\t\t<true/>\n\t" */
	size_t ins_len = 7U + slen + 17U;
	if (in_len + ins_len >= out_cap) return 0U;
	size_t pos = 0U;
	memcpy(out + pos, in, ins_at); pos += ins_at;
	memcpy(out + pos, "\t\t<key>", 7U); pos += 7U;
	memcpy(out + pos, svc_name, slen); pos += slen;
	memcpy(out + pos, "</key>\n\t\t<true/>\n\t", 17U); pos += 17U;
	memcpy(out + pos, in + ins_at, in_len - ins_at);
	pos += in_len - ins_at;
	out[pos] = '\0';
	if (changed_out != NULL) *changed_out = true;
	return pos;
}

#endif /* _VAYU_AIRDROP_PLIST_H_ */
