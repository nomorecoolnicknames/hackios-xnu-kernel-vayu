/*
 * vayu_lockdown_f39_logic.h -- Pure C11 Apple Lockdown + AFC v1 (CFA6LPAA)
 * protocol, policy, and strict root-jail canonicalizer for HakiOS (vayu).
 *
 * Targets BOTH iOS 16.5 (arm64) and iOS 27 (arm64e -fno-ptrauth-returns),
 * as well as POSIX/Linux host ASan+UBSan unit tests.
 *
 * Strictly opt-in behind boot-arg: vayu_lockdown_f39=1 (default 0).
 * Zero secrets; no external dependencies beyond standard C11 headers.
 */
#ifndef VAYU_LOCKDOWN_F39_LOGIC_H
#define VAYU_LOCKDOWN_F39_LOGIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * 1. Boot-arg Policy (vayu_lockdown_f39=1, default 0)
 * ============================================================================ */

#define VAYU_LD_DEFAULT_PORT        62078U
#define VAYU_LD_MAX_FRAME_LEN       262144U /* 256 KiB Lockdown plist frame cap */
#define VAYU_LD_DEFAULT_MEDIA_ROOT  "/var/mobile/Media"
#define VAYU_LD_DEFAULT_UDID_HEX    "000000000000000000000000000000008150f390" /* 40-char hex matching USB iSerialNumber */

static inline bool
vayu_ld_is_hex_char(char c)
{
    return (c >= '0' && c <= '9') ||
           (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}

/* Validate exact 40-char hex iSerialNumber/UDID expected by usbmuxd/libimobiledevice */
static inline bool
vayu_ld_is_valid_udid40(const char *s)
{
    if (s == NULL) {
        return false;
    }
    size_t n = strlen(s);
    if (n != 40U) {
        return false;
    }
    for (size_t i = 0; i < 40U; i++) {
        if (!vayu_ld_is_hex_char(s[i])) {
            return false;
        }
    }
    return true;
}

/* Extract a string boot-arg token (e.g. vayu_usb_serial=<40-hex>) on strict token boundaries */
static inline bool
vayu_ld_bootarg_str(const char *bootargs, const char *key, char *out, size_t out_cap)
{
    if (bootargs == NULL || key == NULL || key[0] == '\0' || out == NULL || out_cap == 0U) {
        return false;
    }
    size_t klen = strlen(key);
    const char *p = bootargs;
    bool found = false;
    while (*p != '\0') {
        while (*p != '\0' && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        const char *tok = p;
        while (*p != '\0' && !(*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) {
            p++;
        }
        size_t tlen = (size_t)(p - tok);
        if (tlen > klen + 1U && memcmp(tok, key, klen) == 0 && tok[klen] == '=') {
            size_t vlen = tlen - klen - 1U;
            if (vlen > 0U && vlen < out_cap) {
                memcpy(out, tok + klen + 1U, vlen);
                out[vlen] = '\0';
                found = true;
            }
        }
    }
    return found;
}

typedef struct vayu_lockdown_policy {
    bool enabled;           /* vayu_lockdown_f39=1 (default 0) */
    bool force_bridge;      /* vayu_lockdown_force=1 (default 0): bind even if stock exists */
    bool allow_write_afc;   /* vayu_lockdown_afc_rw=1 (default 0): read-only by default */
    uint16_t lockdown_port; /* vayu_lockdown_port=<u16> (default 62078) */
} vayu_lockdown_policy_t;

static inline bool
vayu_ld_is_ws(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/*
 * Parse an integer boot-arg strictly on token boundaries.
 * Rejects partial prefix matches (e.g. "xvayu_lockdown_f39=1") and trailing junk.
 */
static inline bool
vayu_ld_bootarg_u32(const char *bootargs, const char *key, uint32_t *out_val)
{
    if (bootargs == NULL || key == NULL || key[0] == '\0' || out_val == NULL) {
        return false;
    }
    size_t klen = strlen(key);
    const char *p = bootargs;
    bool found = false;
    uint32_t val = 0;

    while (*p != '\0') {
        while (*p != '\0' && vayu_ld_is_ws(*p)) {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        const char *tok = p;
        while (*p != '\0' && !vayu_ld_is_ws(*p)) {
            p++;
        }
        size_t tlen = (size_t)(p - tok);
        if (tlen > klen + 1U && memcmp(tok, key, klen) == 0 && tok[klen] == '=') {
            const char *vp = tok + klen + 1U;
            size_t vlen = tlen - klen - 1U;
            if (vlen == 0 || vlen > 10U) {
                continue;
            }
            uint64_t acc = 0;
            bool ok = true;
            for (size_t i = 0; i < vlen; i++) {
                if (vp[i] < '0' || vp[i] > '9') {
                    ok = false;
                    break;
                }
                acc = acc * 10ULL + (uint64_t)(vp[i] - '0');
                if (acc > 0xFFFFFFFFULL) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                val = (uint32_t)acc;
                found = true;
            }
        }
    }

    if (found) {
        *out_val = val;
    }
    return found;
}

static inline vayu_lockdown_policy_t
vayu_lockdown_parse_bootargs(const char *bootargs)
{
    vayu_lockdown_policy_t pol;
    pol.enabled = false;
    pol.force_bridge = false;
    pol.allow_write_afc = false;
    pol.lockdown_port = (uint16_t)VAYU_LD_DEFAULT_PORT;

    uint32_t v = 0;
    if (vayu_ld_bootarg_u32(bootargs, "vayu_lockdown_f39", &v)) {
        pol.enabled = (v != 0U);
    }
    if (vayu_ld_bootarg_u32(bootargs, "vayu_lockdown_force", &v)) {
        pol.force_bridge = (v != 0U);
    }
    if (vayu_ld_bootarg_u32(bootargs, "vayu_lockdown_afc_rw", &v)) {
        pol.allow_write_afc = (v != 0U);
    }
    if (vayu_ld_bootarg_u32(bootargs, "vayu_lockdown_port", &v) && v >= 1U && v <= 65535U) {
        pol.lockdown_port = (uint16_t)v;
    }
    return pol;
}

/* ============================================================================
 * 2. Endianness Helpers
 * ============================================================================ */

static inline uint32_t
vayu_ld_be32_dec(const uint8_t b[4])
{
    return ((uint32_t)b[0] << 24) |
           ((uint32_t)b[1] << 16) |
           ((uint32_t)b[2] << 8)  |
           ((uint32_t)b[3]);
}

static inline void
vayu_ld_be32_enc(uint32_t v, uint8_t b[4])
{
    b[0] = (uint8_t)((v >> 24) & 0xFFU);
    b[1] = (uint8_t)((v >> 16) & 0xFFU);
    b[2] = (uint8_t)((v >> 8) & 0xFFU);
    b[3] = (uint8_t)(v & 0xFFU);
}

static inline uint64_t
vayu_afc_le64_dec(const uint8_t b[8])
{
    return ((uint64_t)b[0]) |
           ((uint64_t)b[1] << 8) |
           ((uint64_t)b[2] << 16) |
           ((uint64_t)b[3] << 24) |
           ((uint64_t)b[4] << 32) |
           ((uint64_t)b[5] << 40) |
           ((uint64_t)b[6] << 48) |
           ((uint64_t)b[7] << 56);
}

static inline void
vayu_afc_le64_enc(uint64_t v, uint8_t b[8])
{
    b[0] = (uint8_t)(v & 0xFFULL);
    b[1] = (uint8_t)((v >> 8) & 0xFFULL);
    b[2] = (uint8_t)((v >> 16) & 0xFFULL);
    b[3] = (uint8_t)((v >> 24) & 0xFFULL);
    b[4] = (uint8_t)((v >> 32) & 0xFFULL);
    b[5] = (uint8_t)((v >> 40) & 0xFFULL);
    b[6] = (uint8_t)((v >> 48) & 0xFFULL);
    b[7] = (uint8_t)((v >> 56) & 0xFFULL);
}

/* ============================================================================
 * 3. Apple Lockdown Wire Framing & XML Plist Parser/Builder
 * ============================================================================ */

static inline size_t
vayu_ld_frame_encode(const char *xml, size_t xml_len, uint8_t *out, size_t out_cap)
{
    if (xml == NULL || out == NULL || xml_len == 0 || xml_len > VAYU_LD_MAX_FRAME_LEN) {
        return 0;
    }
    if (out_cap < xml_len + 4U) {
        return 0;
    }
    vayu_ld_be32_enc((uint32_t)xml_len, out);
    memcpy(out + 4U, xml, xml_len);
    return xml_len + 4U;
}

static inline bool
vayu_ld_frame_decode_len(const uint8_t hdr[4], uint32_t *out_len)
{
    if (hdr == NULL || out_len == NULL) {
        return false;
    }
    uint32_t n = vayu_ld_be32_dec(hdr);
    if (n == 0 || n > VAYU_LD_MAX_FRAME_LEN) {
        return false;
    }
    *out_len = n;
    return true;
}

typedef enum vayu_ld_req_type {
    VAYU_LD_REQ_UNKNOWN = 0,
    VAYU_LD_REQ_QUERY_TYPE,
    VAYU_LD_REQ_GET_VALUE,
    VAYU_LD_REQ_PAIR,
    VAYU_LD_REQ_VALIDATE_PAIR,
    VAYU_LD_REQ_START_SESSION,
    VAYU_LD_REQ_STOP_SESSION,
    VAYU_LD_REQ_START_SERVICE,
    VAYU_LD_REQ_UNPAIR
} vayu_ld_req_type_t;

typedef struct vayu_ld_request {
    vayu_ld_req_type_t type;
    char request_name[64];
    char key[96];
    char domain[96];
    char service[128];
    char host_id[96];
    char system_buid[96];
    char session_id[96];
    bool has_key;
    bool has_domain;
    bool has_service;
    bool has_host_id;
    bool has_escrow_bag;
    bool has_pair_record;
} vayu_ld_request_t;

typedef struct vayu_ld_device_info {
    char product_version[32];  /* e.g. "16.5" or "27.0" */
    char product_type[32];     /* e.g. "iPhone13,2" */
    char unique_device_id[64]; /* non-secret device identifier */
    char device_name[64];      /* e.g. "HakiOS vayu" */
    char activation_state[32]; /* "Activated" */
    char device_class[32];     /* "iPhone" */
    char hardware_model[32];   /* e.g. "D53gAP" */
    char build_version[32];    /* e.g. "20F66" or "24A5264n" */
    bool trusted_host_attached;
    bool has_sep_tls;          /* false when SEP/pairing TLS certs unavailable */
} vayu_ld_device_info_t;

typedef struct vayu_ld_session {
    bool paired;
    bool session_active;
    bool session_ssl;
    uint32_t session_counter;
    char host_id[96];
    char session_id[64];
} vayu_ld_session_t;

static inline void
vayu_ld_device_info_init(vayu_ld_device_info_t *info, bool is_ios27)
{
    if (info == NULL) {
        return;
    }
    memset(info, 0, sizeof(*info));
    if (is_ios27) {
        snprintf(info->product_version, sizeof(info->product_version), "27.0");
        snprintf(info->product_type, sizeof(info->product_type), "iPhone17,1");
        snprintf(info->hardware_model, sizeof(info->hardware_model), "D93AP");
        snprintf(info->build_version, sizeof(info->build_version), "24A5264n");
    } else {
        snprintf(info->product_version, sizeof(info->product_version), "16.5");
        snprintf(info->product_type, sizeof(info->product_type), "iPhone13,2");
        snprintf(info->hardware_model, sizeof(info->hardware_model), "D53gAP");
        snprintf(info->build_version, sizeof(info->build_version), "20F66");
    }
    snprintf(info->unique_device_id, sizeof(info->unique_device_id),
             "%s", VAYU_LD_DEFAULT_UDID_HEX);
    snprintf(info->device_name, sizeof(info->device_name), "HakiOS vayu");
    snprintf(info->activation_state, sizeof(info->activation_state), "Activated");
    snprintf(info->device_class, sizeof(info->device_class), "iPhone");
    info->trusted_host_attached = true;
    info->has_sep_tls = false;
}

/*
 * Safe bounded string append helpers for XML plist construction.
 */
typedef struct vayu_sbuf {
    char *buf;
    size_t cap;
    size_t len;
    bool overflow;
} vayu_sbuf_t;

static inline void
vayu_sbuf_init(vayu_sbuf_t *sb, char *buf, size_t cap)
{
    sb->buf = buf;
    sb->cap = cap;
    sb->len = 0;
    sb->overflow = (buf == NULL || cap == 0);
    if (!sb->overflow) {
        sb->buf[0] = '\0';
    }
}

static inline void
vayu_sbuf_puts(vayu_sbuf_t *sb, const char *s)
{
    if (sb->overflow || s == NULL) {
        return;
    }
    size_t n = strlen(s);
    if (n >= sb->cap - sb->len) {
        sb->overflow = true;
        return;
    }
    memcpy(sb->buf + sb->len, s, n);
    sb->len += n;
    sb->buf[sb->len] = '\0';
}

static inline void
vayu_sbuf_put_xml_escaped(vayu_sbuf_t *sb, const char *s)
{
    if (sb->overflow || s == NULL) {
        return;
    }
    for (const char *p = s; *p != '\0'; p++) {
        switch (*p) {
        case '&':  vayu_sbuf_puts(sb, "&amp;");  break;
        case '<':  vayu_sbuf_puts(sb, "&lt;");   break;
        case '>':  vayu_sbuf_puts(sb, "&gt;");   break;
        case '"':  vayu_sbuf_puts(sb, "&quot;"); break;
        case '\'': vayu_sbuf_puts(sb, "&apos;"); break;
        default:
            if (sb->len + 1U >= sb->cap) {
                sb->overflow = true;
                return;
            }
            sb->buf[sb->len++] = *p;
            sb->buf[sb->len] = '\0';
            break;
        }
    }
}

static inline void
vayu_sbuf_put_kv_string(vayu_sbuf_t *sb, const char *k, const char *v)
{
    vayu_sbuf_puts(sb, "\t<key>");
    vayu_sbuf_put_xml_escaped(sb, k);
    vayu_sbuf_puts(sb, "</key>\n\t<string>");
    vayu_sbuf_put_xml_escaped(sb, v);
    vayu_sbuf_puts(sb, "</string>\n");
}

static inline void
vayu_sbuf_put_kv_bool(vayu_sbuf_t *sb, const char *k, bool v)
{
    vayu_sbuf_puts(sb, "\t<key>");
    vayu_sbuf_put_xml_escaped(sb, k);
    vayu_sbuf_puts(sb, v ? "</key>\n\t<true/>\n" : "</key>\n\t<false/>\n");
}

static inline void
vayu_sbuf_put_kv_u32(vayu_sbuf_t *sb, const char *k, uint32_t v)
{
    char num[16];
    snprintf(num, sizeof(num), "%u", (unsigned)v);
    vayu_sbuf_puts(sb, "\t<key>");
    vayu_sbuf_put_xml_escaped(sb, k);
    vayu_sbuf_puts(sb, "</key>\n\t<integer>");
    vayu_sbuf_puts(sb, num);
    vayu_sbuf_puts(sb, "</integer>\n");
}

static inline void
vayu_sbuf_plist_begin(vayu_sbuf_t *sb)
{
    vayu_sbuf_puts(sb,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
        "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n"
        "<dict>\n");
}

static inline void
vayu_sbuf_plist_end(vayu_sbuf_t *sb)
{
    vayu_sbuf_puts(sb, "</dict>\n</plist>\n");
}

/*
 * Find a `<key>NAME</key>` tag in an XML plist buffer (bounded by xml_len) and
 * return a pointer immediately after `</key>` (skipping whitespace), or NULL.
 */
static inline const char *
vayu_ld_find_key_value(const char *xml, size_t xml_len, const char *key_name)
{
    if (xml == NULL || key_name == NULL || xml_len == 0) {
        return NULL;
    }
    char needle[144];
    int nlen = snprintf(needle, sizeof(needle), "<key>%s</key>", key_name);
    if (nlen <= 0 || (size_t)nlen >= sizeof(needle) || (size_t)nlen > xml_len) {
        return NULL;
    }
    const char *end = xml + xml_len;
    const char *p = xml;
    size_t nl = (size_t)nlen;

    while (p + nl <= end) {
        if (memcmp(p, needle, nl) == 0) {
            const char *v = p + nl;
            while (v < end && vayu_ld_is_ws(*v)) {
                v++;
            }
            return (v < end) ? v : NULL;
        }
        p++;
    }
    return NULL;
}

static inline bool
vayu_ld_extract_string(const char *xml, size_t xml_len, const char *key_name,
                       char *out, size_t out_cap)
{
    if (out == NULL || out_cap == 0) {
        return false;
    }
    out[0] = '\0';
    const char *v = vayu_ld_find_key_value(xml, xml_len, key_name);
    if (v == NULL) {
        return false;
    }
    const char *end = xml + xml_len;
    const char *open_tag = "<string>";
    const char *close_tag = "</string>";
    size_t olen = 8U;
    size_t clen = 9U;

    if ((size_t)(end - v) < olen || memcmp(v, open_tag, olen) != 0) {
        return false;
    }
    const char *s = v + olen;
    const char *e = s;
    while (e + clen <= end) {
        if (memcmp(e, close_tag, clen) == 0) {
            size_t slen = (size_t)(e - s);
            if (slen >= out_cap) {
                return false;
            }
            memcpy(out, s, slen);
            out[slen] = '\0';
            return true;
        }
        e++;
    }
    return false;
}

static inline bool
vayu_ld_parse_request(const char *xml, size_t xml_len, vayu_ld_request_t *req)
{
    if (xml == NULL || xml_len == 0 || req == NULL) {
        return false;
    }
    memset(req, 0, sizeof(*req));

    if (!vayu_ld_extract_string(xml, xml_len, "Request",
                                req->request_name, sizeof(req->request_name))) {
        return false;
    }

    if (strcmp(req->request_name, "QueryType") == 0) {
        req->type = VAYU_LD_REQ_QUERY_TYPE;
    } else if (strcmp(req->request_name, "GetValue") == 0) {
        req->type = VAYU_LD_REQ_GET_VALUE;
    } else if (strcmp(req->request_name, "Pair") == 0) {
        req->type = VAYU_LD_REQ_PAIR;
    } else if (strcmp(req->request_name, "ValidatePair") == 0) {
        req->type = VAYU_LD_REQ_VALIDATE_PAIR;
    } else if (strcmp(req->request_name, "StartSession") == 0) {
        req->type = VAYU_LD_REQ_START_SESSION;
    } else if (strcmp(req->request_name, "StopSession") == 0) {
        req->type = VAYU_LD_REQ_STOP_SESSION;
    } else if (strcmp(req->request_name, "StartService") == 0) {
        req->type = VAYU_LD_REQ_START_SERVICE;
    } else if (strcmp(req->request_name, "Unpair") == 0) {
        req->type = VAYU_LD_REQ_UNPAIR;
    } else {
        req->type = VAYU_LD_REQ_UNKNOWN;
    }

    req->has_key = vayu_ld_extract_string(xml, xml_len, "Key", req->key, sizeof(req->key));
    req->has_domain = vayu_ld_extract_string(xml, xml_len, "Domain", req->domain, sizeof(req->domain));
    req->has_service = vayu_ld_extract_string(xml, xml_len, "Service", req->service, sizeof(req->service));
    req->has_host_id = vayu_ld_extract_string(xml, xml_len, "HostID", req->host_id, sizeof(req->host_id));
    (void)vayu_ld_extract_string(xml, xml_len, "SystemBUID", req->system_buid, sizeof(req->system_buid));
    (void)vayu_ld_extract_string(xml, xml_len, "SessionID", req->session_id, sizeof(req->session_id));
    req->has_escrow_bag = (vayu_ld_find_key_value(xml, xml_len, "EscrowBag") != NULL);
    req->has_pair_record = (vayu_ld_find_key_value(xml, xml_len, "PairRecord") != NULL);
    return true;
}

static inline bool
vayu_ld_handle_request(const vayu_ld_request_t *req,
                       vayu_ld_session_t *sess,
                       const vayu_ld_device_info_t *info,
                       uint16_t afc_port,
                       char *out_xml,
                       size_t out_cap,
                       size_t *out_len)
{
    if (req == NULL || sess == NULL || info == NULL || out_xml == NULL || out_cap < 128U) {
        return false;
    }
    vayu_sbuf_t sb;
    vayu_sbuf_init(&sb, out_xml, out_cap);
    vayu_sbuf_plist_begin(&sb);

    switch (req->type) {
    case VAYU_LD_REQ_QUERY_TYPE:
        vayu_sbuf_put_kv_string(&sb, "Request", "QueryType");
        vayu_sbuf_put_kv_string(&sb, "Type", "com.apple.mobile.lockdown");
        break;

    case VAYU_LD_REQ_GET_VALUE:
        vayu_sbuf_put_kv_string(&sb, "Request", "GetValue");
        if (req->has_domain && req->domain[0] != '\0') {
            vayu_sbuf_put_kv_string(&sb, "Domain", req->domain);
        }
        if (req->has_key && req->key[0] != '\0') {
            vayu_sbuf_put_kv_string(&sb, "Key", req->key);
            if (strcmp(req->key, "ProductVersion") == 0) {
                vayu_sbuf_put_kv_string(&sb, "Value", info->product_version);
            } else if (strcmp(req->key, "ProductType") == 0) {
                vayu_sbuf_put_kv_string(&sb, "Value", info->product_type);
            } else if (strcmp(req->key, "UniqueDeviceID") == 0) {
                vayu_sbuf_put_kv_string(&sb, "Value", info->unique_device_id);
            } else if (strcmp(req->key, "DeviceName") == 0) {
                vayu_sbuf_put_kv_string(&sb, "Value", info->device_name);
            } else if (strcmp(req->key, "ActivationState") == 0) {
                vayu_sbuf_put_kv_string(&sb, "Value", info->activation_state);
            } else if (strcmp(req->key, "TrustedHostAttached") == 0) {
                vayu_sbuf_put_kv_bool(&sb, "Value", info->trusted_host_attached || sess->paired);
            } else if (strcmp(req->key, "DeviceClass") == 0) {
                vayu_sbuf_put_kv_string(&sb, "Value", info->device_class);
            } else if (strcmp(req->key, "HardwareModel") == 0) {
                vayu_sbuf_put_kv_string(&sb, "Value", info->hardware_model);
            } else if (strcmp(req->key, "BuildVersion") == 0) {
                vayu_sbuf_put_kv_string(&sb, "Value", info->build_version);
            } else if (strcmp(req->key, "HostAttached") == 0) {
                vayu_sbuf_put_kv_bool(&sb, "Value", true);
            } else if (strcmp(req->key, "PasswordProtected") == 0) {
                vayu_sbuf_put_kv_bool(&sb, "Value", false);
            } else if (strcmp(req->key, "ProtocolVersion") == 0) {
                vayu_sbuf_put_kv_string(&sb, "Value", "2");
            } else {
                vayu_sbuf_put_kv_string(&sb, "Error", "MissingValue");
            }
        } else {
            /* Full device info dictionary (used by ideviceinfo without -k) */
            vayu_sbuf_puts(&sb, "\t<key>Value</key>\n\t<dict>\n");
            vayu_sbuf_put_kv_string(&sb, "ActivationState", info->activation_state);
            vayu_sbuf_put_kv_string(&sb, "BuildVersion", info->build_version);
            vayu_sbuf_put_kv_string(&sb, "DeviceClass", info->device_class);
            vayu_sbuf_put_kv_string(&sb, "DeviceName", info->device_name);
            vayu_sbuf_put_kv_string(&sb, "HardwareModel", info->hardware_model);
            vayu_sbuf_put_kv_bool(&sb, "HostAttached", true);
            vayu_sbuf_put_kv_bool(&sb, "PasswordProtected", false);
            vayu_sbuf_put_kv_string(&sb, "ProductType", info->product_type);
            vayu_sbuf_put_kv_string(&sb, "ProductVersion", info->product_version);
            vayu_sbuf_put_kv_string(&sb, "ProtocolVersion", "2");
            vayu_sbuf_put_kv_bool(&sb, "TrustedHostAttached",
                                  info->trusted_host_attached || sess->paired);
            vayu_sbuf_put_kv_string(&sb, "UniqueDeviceID", info->unique_device_id);
            vayu_sbuf_puts(&sb, "\t</dict>\n");
        }
        break;

    case VAYU_LD_REQ_PAIR:
        vayu_sbuf_put_kv_string(&sb, "Request", "Pair");
        sess->paired = true;
        if (req->has_host_id && req->host_id[0] != '\0') {
            snprintf(sess->host_id, sizeof(sess->host_id), "%s", req->host_id);
        }
        /* Return empty EscrowBag data element (standard Lockdown Pair ack) */
        vayu_sbuf_puts(&sb, "\t<key>EscrowBag</key>\n\t<data></data>\n");
        break;

    case VAYU_LD_REQ_VALIDATE_PAIR:
        vayu_sbuf_put_kv_string(&sb, "Request", "ValidatePair");
        if (req->has_pair_record || req->has_host_id || sess->paired) {
            sess->paired = true;
        } else {
            vayu_sbuf_put_kv_string(&sb, "Error", "InvalidHostID");
        }
        break;

    case VAYU_LD_REQ_START_SESSION: {
        vayu_sbuf_put_kv_string(&sb, "Request", "StartSession");
        sess->session_counter++;
        sess->session_active = true;
        if (req->has_host_id && req->host_id[0] != '\0') {
            snprintf(sess->host_id, sizeof(sess->host_id), "%s", req->host_id);
            sess->paired = true;
        }
        bool use_ssl = (info->has_sep_tls && sess->paired);
        sess->session_ssl = use_ssl;
        snprintf(sess->session_id, sizeof(sess->session_id),
                 "VAYU-F39-0000-0000-%08X", (unsigned)sess->session_counter);
        vayu_sbuf_put_kv_bool(&sb, "EnableSessionSSL", use_ssl);
        vayu_sbuf_put_kv_string(&sb, "SessionID", sess->session_id);
        break;
    }

    case VAYU_LD_REQ_STOP_SESSION:
        vayu_sbuf_put_kv_string(&sb, "Request", "StopSession");
        sess->session_active = false;
        sess->session_ssl = false;
        break;

    case VAYU_LD_REQ_UNPAIR:
        vayu_sbuf_put_kv_string(&sb, "Request", "Unpair");
        sess->paired = false;
        sess->session_active = false;
        sess->session_ssl = false;
        break;

    case VAYU_LD_REQ_START_SERVICE:
        vayu_sbuf_put_kv_string(&sb, "Request", "StartService");
        if (req->has_service && strcmp(req->service, "com.apple.afc") == 0 && afc_port != 0U) {
            bool svc_ssl = (info->has_sep_tls && sess->paired);
            vayu_sbuf_put_kv_string(&sb, "Service", "com.apple.afc");
            vayu_sbuf_put_kv_u32(&sb, "Port", (uint32_t)afc_port);
            vayu_sbuf_put_kv_bool(&sb, "EnableServiceSSL", svc_ssl);
        } else {
            vayu_sbuf_put_kv_string(&sb, "Error", "InvalidService");
        }
        break;

    default:
        vayu_sbuf_put_kv_string(&sb, "Request",
                                req->request_name[0] ? req->request_name : "Unknown");
        vayu_sbuf_put_kv_string(&sb, "Error", "InvalidRequest");
        break;
    }

    vayu_sbuf_plist_end(&sb);
    if (sb.overflow) {
        return false;
    }
    if (out_len != NULL) {
        *out_len = sb.len;
    }
    return true;
}

/* ============================================================================
 * 4. Apple AFC v1 Wire Framing (CFA6LPAA, 40-byte header)
 * ============================================================================ */

#define VAYU_AFC_MAGIC_STR          "CFA6LPAA"
#define VAYU_AFC_MAGIC_U64          0x4141504C36414643ULL /* LE bytes "CFA6LPAA" */
#define VAYU_AFC_HDR_SIZE           40U
#define VAYU_AFC_MAX_PACKET_SIZE    (4U * 1024U * 1024U)  /* 4 MiB safety cap */
#define VAYU_AFC_MAX_READ_CHUNK     (1024U * 1024U)       /* 1 MiB per FILE_READ */

/* Official Apple AFC v1 operations */
#define VAYU_AFC_OP_STATUS          0x00000001ULL
#define VAYU_AFC_OP_DATA            0x00000002ULL
#define VAYU_AFC_OP_READ_DIR        0x00000003ULL
#define VAYU_AFC_OP_GET_FILE_INFO   0x0000000AULL
#define VAYU_AFC_OP_GET_DEV_INFO    0x0000000BULL
#define VAYU_AFC_OP_FILE_OPEN       0x0000000DULL
#define VAYU_AFC_OP_FILE_OPEN_RES   0x0000000EULL
#define VAYU_AFC_OP_FILE_READ       0x0000000FULL
#define VAYU_AFC_OP_FILE_SEEK       0x00000011ULL
#define VAYU_AFC_OP_FILE_TELL       0x00000012ULL
#define VAYU_AFC_OP_FILE_TELL_RES   0x00000013ULL
#define VAYU_AFC_OP_FILE_CLOSE      0x00000014ULL

/* Official Apple AFC v1 error codes */
#define VAYU_AFC_E_SUCCESS          0ULL
#define VAYU_AFC_E_UNKNOWN_HEADER   1ULL
#define VAYU_AFC_E_NO_RESOURCES     2ULL
#define VAYU_AFC_E_READ_ERROR       3ULL
#define VAYU_AFC_E_WRITE_ERROR      4ULL
#define VAYU_AFC_E_UNKNOWN_PACKET   5ULL
#define VAYU_AFC_E_INVALID_ARG      6ULL
#define VAYU_AFC_E_OBJECT_NOT_FOUND 8ULL
#define VAYU_AFC_E_OBJECT_IS_DIR    9ULL
#define VAYU_AFC_E_PERM_DENIED      10ULL
#define VAYU_AFC_E_OP_NOT_SUPPORTED 12ULL
#define VAYU_AFC_E_END_OF_DATA      15ULL
#define VAYU_AFC_E_IO_ERROR         22ULL

/* Official Apple AFC open modes */
#define VAYU_AFC_FOPEN_RDONLY       1ULL
#define VAYU_AFC_FOPEN_RW           2ULL
#define VAYU_AFC_FOPEN_WRONLY       3ULL
#define VAYU_AFC_FOPEN_WR           4ULL
#define VAYU_AFC_FOPEN_APPEND       5ULL
#define VAYU_AFC_FOPEN_RDAPPEND     6ULL

typedef struct vayu_afc_hdr {
    uint64_t magic;
    uint64_t entire_length;
    uint64_t this_length;
    uint64_t packet_num;
    uint64_t operation;
} vayu_afc_hdr_t;

static inline void
vayu_afc_hdr_encode(const vayu_afc_hdr_t *h, uint8_t out[VAYU_AFC_HDR_SIZE])
{
    vayu_afc_le64_enc(h->magic, out + 0U);
    vayu_afc_le64_enc(h->entire_length, out + 8U);
    vayu_afc_le64_enc(h->this_length, out + 16U);
    vayu_afc_le64_enc(h->packet_num, out + 24U);
    vayu_afc_le64_enc(h->operation, out + 32U);
}

static inline bool
vayu_afc_hdr_decode(const uint8_t in[VAYU_AFC_HDR_SIZE],
                    vayu_afc_hdr_t *h,
                    uint64_t max_entire)
{
    if (in == NULL || h == NULL) {
        return false;
    }
    h->magic         = vayu_afc_le64_dec(in + 0U);
    h->entire_length = vayu_afc_le64_dec(in + 8U);
    h->this_length   = vayu_afc_le64_dec(in + 16U);
    h->packet_num    = vayu_afc_le64_dec(in + 24U);
    h->operation     = vayu_afc_le64_dec(in + 32U);

    if (h->magic != VAYU_AFC_MAGIC_U64) {
        return false;
    }
    if (h->this_length < VAYU_AFC_HDR_SIZE || h->entire_length < h->this_length) {
        return false;
    }
    if (max_entire != 0ULL && h->entire_length > max_entire) {
        return false;
    }
    return true;
}

static inline void
vayu_afc_build_status(uint64_t packet_num, uint64_t status_code, uint8_t out[48])
{
    vayu_afc_hdr_t h;
    h.magic = VAYU_AFC_MAGIC_U64;
    h.entire_length = 48ULL;
    h.this_length = 48ULL;
    h.packet_num = packet_num;
    h.operation = VAYU_AFC_OP_STATUS;
    vayu_afc_hdr_encode(&h, out);
    vayu_afc_le64_enc(status_code, out + 40U);
}

static inline void
vayu_afc_build_open_res(uint64_t packet_num, uint64_t handle, uint8_t out[48])
{
    vayu_afc_hdr_t h;
    h.magic = VAYU_AFC_MAGIC_U64;
    h.entire_length = 48ULL;
    h.this_length = 48ULL;
    h.packet_num = packet_num;
    h.operation = VAYU_AFC_OP_FILE_OPEN_RES;
    vayu_afc_hdr_encode(&h, out);
    vayu_afc_le64_enc(handle, out + 40U);
}

static inline void
vayu_afc_build_tell_res(uint64_t packet_num, uint64_t pos, uint8_t out[48])
{
    vayu_afc_hdr_t h;
    h.magic = VAYU_AFC_MAGIC_U64;
    h.entire_length = 48ULL;
    h.this_length = 48ULL;
    h.packet_num = packet_num;
    h.operation = VAYU_AFC_OP_FILE_TELL_RES;
    vayu_afc_hdr_encode(&h, out);
    vayu_afc_le64_enc(pos, out + 40U);
}

/*
 * Extract a path string from an AFC request payload.
 * Allows a single trailing NUL (standard AFC wire format), or no trailing NUL,
 * while strictly REJECTING interior embedded NUL bytes (e.g. "DCIM\0/../etc").
 */
static inline bool
vayu_afc_extract_path(const uint8_t *body, size_t body_len,
                      const char **path_out, size_t *path_len_out)
{
    if (body == NULL || path_out == NULL || path_len_out == NULL || body_len == 0) {
        return false;
    }
    size_t slen = body_len;
    if (body[body_len - 1U] == 0U) {
        slen = body_len - 1U;
    }
    for (size_t i = 0; i < slen; i++) {
        if (body[i] == 0U) {
            return false; /* embedded NUL smuggling rejected */
        }
    }
    *path_out = (const char *)body;
    *path_len_out = slen;
    return true;
}

static inline bool
vayu_afc_parse_open_req(const uint8_t *body, size_t body_len,
                        uint64_t *mode_out,
                        const char **path_out, size_t *path_len_out)
{
    if (body == NULL || body_len < 9U || mode_out == NULL) {
        return false;
    }
    *mode_out = vayu_afc_le64_dec(body);
    return vayu_afc_extract_path(body + 8U, body_len - 8U, path_out, path_len_out);
}

static inline bool
vayu_afc_parse_read_req(const uint8_t *body, size_t body_len,
                        uint64_t *handle_out, uint64_t *length_out)
{
    if (body == NULL || body_len < 16U || handle_out == NULL || length_out == NULL) {
        return false;
    }
    *handle_out = vayu_afc_le64_dec(body + 0U);
    *length_out = vayu_afc_le64_dec(body + 8U);
    return true;
}

static inline bool
vayu_afc_parse_close_req(const uint8_t *body, size_t body_len, uint64_t *handle_out)
{
    if (body == NULL || body_len < 8U || handle_out == NULL) {
        return false;
    }
    *handle_out = vayu_afc_le64_dec(body);
    return true;
}

static inline bool
vayu_afc_parse_seek_req(const uint8_t *body, size_t body_len,
                        uint64_t *handle_out, uint64_t *whence_out, int64_t *offset_out)
{
    if (body == NULL || body_len < 24U || !handle_out || !whence_out || !offset_out) {
        return false;
    }
    *handle_out = vayu_afc_le64_dec(body + 0U);
    *whence_out = vayu_afc_le64_dec(body + 8U);
    *offset_out = (int64_t)vayu_afc_le64_dec(body + 16U);
    return true;
}

static inline bool
vayu_afc_dirent_append(uint8_t *buf, size_t cap, size_t *pos, const char *name)
{
    if (buf == NULL || pos == NULL || name == NULL) {
        return false;
    }
    size_t n = strlen(name) + 1U;
    if (n > cap - *pos) {
        return false;
    }
    memcpy(buf + *pos, name, n);
    *pos += n;
    return true;
}

static inline bool
vayu_afc_kv_append(uint8_t *buf, size_t cap, size_t *pos, const char *k, const char *v)
{
    if (buf == NULL || pos == NULL || k == NULL || v == NULL) {
        return false;
    }
    size_t kn = strlen(k) + 1U;
    size_t vn = strlen(v) + 1U;
    if (kn + vn > cap - *pos) {
        return false;
    }
    memcpy(buf + *pos, k, kn);
    *pos += kn;
    memcpy(buf + *pos, v, vn);
    *pos += vn;
    return true;
}

/* ============================================================================
 * 5. Strict Root-Jailed Path Canonicalizer (/var/mobile/Media)
 * ============================================================================ */

#define VAYU_AFC_MAX_REL_PATH       1024U

/*
 * Check that a resolved canonical absolute path stays strictly within root_real.
 * Prevents sibling-prefix bypasses such as "/var/mobile/Media2" vs "/var/mobile/Media".
 */
static inline bool
vayu_afc_is_within_root(const char *root_real, const char *resolved_real)
{
    if (root_real == NULL || resolved_real == NULL || root_real[0] != '/' || resolved_real[0] != '/') {
        return false;
    }
    size_t rlen = strlen(root_real);
    while (rlen > 1U && root_real[rlen - 1U] == '/') {
        rlen--;
    }
    if (rlen == 1U && root_real[0] == '/') {
        return true;
    }
    size_t plen = strlen(resolved_real);
    if (plen < rlen) {
        return false;
    }
    if (memcmp(resolved_real, root_real, rlen) != 0) {
        return false;
    }
    return (plen == rlen || resolved_real[rlen] == '/');
}

/*
 * Strictly canonicalize an untrusted AFC request path under `root` (e.g. "/var/mobile/Media").
 *
 * Security invariants:
 *  - Rejects embedded NUL bytes inside req_path[0..req_len-1]
 *  - Rejects backslashes '\\' and ASCII control characters (< 0x20)
 *  - Rejects ANY ".." path segment anywhere in the path (zero parent traversal!)
 *  - Normalizes leading/repeated slashes and "." segments safely
 *  - Always outputs an absolute path starting with normalized `root`
 *  - Runtime callers MUST additionally verify symlinks via realpath()/lstat()/O_NOFOLLOW
 *    against vayu_afc_is_within_root().
 */
static inline bool
vayu_afc_jail_canonicalize(const char *root,
                           const char *req_path,
                           size_t req_len,
                           char *out_path,
                           size_t out_cap)
{
    if (root == NULL || root[0] != '/' || out_path == NULL || out_cap < 2U) {
        return false;
    }
    if (req_path == NULL && req_len != 0U) {
        return false;
    }
    if (req_len > VAYU_AFC_MAX_REL_PATH) {
        return false;
    }

    /* Normalize root (strip trailing slashes except "/") */
    size_t rlen = strlen(root);
    while (rlen > 1U && root[rlen - 1U] == '/') {
        rlen--;
    }
    if (rlen >= out_cap) {
        return false;
    }
    memcpy(out_path, root, rlen);
    size_t pos = rlen;
    out_path[pos] = '\0';

    /* Pre-scan untrusted bytes for NUL, backslash, or control characters */
    for (size_t i = 0; i < req_len; i++) {
        unsigned char c = (unsigned char)req_path[i];
        if (c == 0U || c == (unsigned char)'\\' || c < 0x20U) {
            out_path[0] = '\0';
            return false;
        }
    }

    /* Parse '/' delimited components */
    size_t i = 0;
    while (i < req_len) {
        while (i < req_len && req_path[i] == '/') {
            i++;
        }
        if (i >= req_len) {
            break;
        }
        size_t seg_start = i;
        while (i < req_len && req_path[i] != '/') {
            i++;
        }
        size_t seg_len = i - seg_start;
        const char *seg = req_path + seg_start;

        if (seg_len == 1U && seg[0] == '.') {
            continue;
        }
        if (seg_len == 2U && seg[0] == '.' && seg[1] == '.') {
            out_path[0] = '\0';
            return false; /* strict rejection of all '..' components */
        }

        /* Append '/' if out_path does not already end in '/' */
        if (pos == 0 || out_path[pos - 1U] != '/') {
            if (pos + 1U >= out_cap) {
                out_path[0] = '\0';
                return false;
            }
            out_path[pos++] = '/';
        }
        if (seg_len >= out_cap - pos) {
            out_path[0] = '\0';
            return false;
        }
        memcpy(out_path + pos, seg, seg_len);
        pos += seg_len;
        out_path[pos] = '\0';
    }

    return true;
}

#endif /* VAYU_LOCKDOWN_F39_LOGIC_H */
