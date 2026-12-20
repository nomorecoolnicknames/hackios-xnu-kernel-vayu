/*
 * test_f42_01_afc.c -- C11 ASan + UBSan verification suite for
 * HakiOS Round f42 (F42-01) Apple Lockdown + AFC v1 (CFA6LPAA) READ_DIR /
 * GET_FILE_INFO / GET_DEV_INFO / FILE_READ wire-framing & large-dir/symlink fix.
 *
 * Build & run:
 *   python3 -m ziglang cc -std=c11 -Wall -Wextra -Werror \
 *      -fsanitize=address,undefined -pthread \
 *      test_f42_01_afc.c -o test_f42_01_afc && ./test_f42_01_afc
 */
#define VAYU_LOCKDOWN_BRIDGE_NO_MAIN 1
#include "vayu_lockdown_bridge.f42.c"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg) do {                                            \
    if (cond) {                                                          \
        g_pass++;                                                        \
    } else {                                                             \
        g_fail++;                                                        \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg);  \
    }                                                                    \
} while (0)

/* ============================================================================
 * 1. Boot-arg Policy & Error Constant Alignment Tests
 * ============================================================================ */

static void
test_bootargs_and_error_codes(void)
{
    vayu_lockdown_policy_t p;

    p = vayu_lockdown_parse_bootargs(NULL);
    CHECK(!p.enabled && p.lockdown_port == 62078U, "NULL bootargs default off");

    p = vayu_lockdown_parse_bootargs("xvayu_lockdown_f39=1 vayu_lockdown_f39_extra=1");
    CHECK(!p.enabled, "substring prefix traps rejected");

    p = vayu_lockdown_parse_bootargs("serial=3 vayu_lockdown_f39=1 vayu_lockdown_port=62099");
    CHECK(p.enabled && p.lockdown_port == 62099U && !p.allow_write_afc,
          "explicit vayu_lockdown_f39=1 + custom port enabled");

    /* Verify AFC error codes match apple_usb_sync_tool.f42.py AFC_ERR_NAMES */
    CHECK(VAYU_AFC_E_SUCCESS == 0ULL, "E_SUCCESS == 0");
    CHECK(VAYU_AFC_E_OBJECT_NOT_FOUND == 8ULL, "E_OBJECT_NOT_FOUND == 8");
    CHECK(VAYU_AFC_E_OBJECT_IS_DIR == 9ULL, "E_OBJECT_IS_DIR == 9");
    CHECK(VAYU_AFC_E_PERM_DENIED == 10ULL, "E_PERM_DENIED == 10");
    CHECK(VAYU_AFC_E_OP_NOT_SUPPORTED == 12ULL, "E_OP_NOT_SUPPORTED == 12");
    CHECK(VAYU_AFC_E_END_OF_DATA == 15ULL, "E_END_OF_DATA == 15");
    CHECK(VAYU_AFC_E_IO_ERROR == 22ULL, "E_IO_ERROR == 22");
}

/* ============================================================================
 * 2. Lockdown Protocol & Path Jail Canonicalizer Sanity Tests
 * ============================================================================ */

static void
test_lockdown_and_jail(void)
{
    vayu_ld_device_info_t info16, info27;
    vayu_detect_device_info(&info16);
    CHECK(strcmp(info16.device_class, "iPhone") == 0, "vayu_detect_device_info populates device_class");
    vayu_ld_device_info_init(&info16, false);
    vayu_ld_device_info_init(&info27, true);
    CHECK(strcmp(info16.product_version, "16.5") == 0, "iOS 16.5 profile version");
    CHECK(strcmp(info27.product_version, "27.0") == 0, "iOS 27 profile version");
    CHECK(vayu_ld_is_valid_udid40(info16.unique_device_id), "i16 default UDID 40-hex");
    CHECK(vayu_ld_is_valid_udid40(info27.unique_device_id), "i27 default UDID 40-hex");
    vayu_load_usb_serial_udid(&info27, "vayu_lockdown_f39=1 vayu_usb_serial=0123456789abcdef0123456789abcdef8150f420");
    CHECK(strcmp(info27.unique_device_id, "0123456789abcdef0123456789abcdef8150f420") == 0,
          "vayu_load_usb_serial_udid overrides UDID with 40-hex boot-arg");

    const char *root = "/var/mobile/Media";
    char out[512];
    CHECK(vayu_afc_jail_canonicalize(root, "/DCIM/100APPLE", 14U, out, sizeof(out)) &&
          strcmp(out, "/var/mobile/Media/DCIM/100APPLE") == 0,
          "canonicalize /DCIM/100APPLE");
    CHECK(!vayu_afc_jail_canonicalize(root, "/DCIM/../../etc/passwd", 22U, out, sizeof(out)),
          "reject .. traversal");
    CHECK(!vayu_afc_is_within_root("/var/mobile/Media", "/var/mobile/Media2/secret"),
          "reject sibling prefix Media2");
}

/* ============================================================================
 * 3. Live Loopback Helpers
 * ============================================================================ */

static int
connect_loopback(uint16_t port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool
ld_rpc(int fd, const char *req_xml, char *resp_buf, size_t resp_cap)
{
    uint8_t frame[2048];
    size_t flen = vayu_ld_frame_encode(req_xml, strlen(req_xml), frame, sizeof(frame));
    if (flen == 0U || !vayu_write_exact(fd, frame, flen)) {
        return false;
    }
    uint8_t hdr[4];
    uint32_t rlen = 0;
    if (!vayu_read_exact(fd, hdr, 4U) || !vayu_ld_frame_decode_len(hdr, &rlen) ||
        rlen >= resp_cap) {
        return false;
    }
    if (!vayu_read_exact(fd, resp_buf, (size_t)rlen)) {
        return false;
    }
    resp_buf[rlen] = '\0';
    return true;
}

static bool
afc_rpc(int fd, uint64_t pkt_num, uint64_t op,
        const void *body, size_t body_len,
        vayu_afc_hdr_t *resp_hdr, uint8_t **resp_body_out, size_t *resp_len_out)
{
    vayu_afc_hdr_t req_hdr;
    req_hdr.magic = VAYU_AFC_MAGIC_U64;
    req_hdr.entire_length = (uint64_t)VAYU_AFC_HDR_SIZE + (uint64_t)body_len;
    req_hdr.this_length = req_hdr.entire_length;
    req_hdr.packet_num = pkt_num;
    req_hdr.operation = op;

    uint8_t raw[VAYU_AFC_HDR_SIZE];
    vayu_afc_hdr_encode(&req_hdr, raw);
    if (!vayu_write_exact(fd, raw, sizeof(raw))) {
        return false;
    }
    if (body_len > 0U && !vayu_write_exact(fd, body, body_len)) {
        return false;
    }

    uint8_t rhdr[VAYU_AFC_HDR_SIZE];
    if (!vayu_read_exact(fd, rhdr, sizeof(rhdr)) ||
        !vayu_afc_hdr_decode(rhdr, resp_hdr, VAYU_AFC_MAX_PACKET_SIZE)) {
        return false;
    }
    size_t rlen = (size_t)(resp_hdr->entire_length - VAYU_AFC_HDR_SIZE);
    uint8_t *rbuf = NULL;
    if (rlen > 0U) {
        rbuf = (uint8_t *)malloc(rlen);
        if (rbuf == NULL || !vayu_read_exact(fd, rbuf, rlen)) {
            free(rbuf);
            return false;
        }
    }
    *resp_body_out = rbuf;
    *resp_len_out = rlen;
    return true;
}

/* ============================================================================
 * 4. F42-01 Live Wire-Framing, DCIM/Symlink, and Large-Directory (>64KiB) Tests
 * ============================================================================ */

static void
test_f42_01_live_afc_wire_and_large_dir(void)
{
    char tmpl[] = "/tmp/f42_01_afc_jail_XXXXXX";
    char *base = mkdtemp(tmpl);
    CHECK(base != NULL, "mkdtemp jail base");
    if (base == NULL) {
        return;
    }

    char media_dir[512], dcim_dir[512], apple_dir[512], sub_dir[512], large_dir[512];
    char mp4_path[512], jpg_path[512], outside_path[512];
    char evil_link[512], dangling_link[512], intra_link[512];

    snprintf(media_dir, sizeof(media_dir), "%s/Media", base);
    snprintf(dcim_dir, sizeof(dcim_dir), "%s/Media/DCIM", base);
    snprintf(apple_dir, sizeof(apple_dir), "%s/Media/DCIM/100APPLE", base);
    snprintf(sub_dir, sizeof(sub_dir), "%s/Media/DCIM/100APPLE/sub_album", base);
    snprintf(large_dir, sizeof(large_dir), "%s/Media/DCIM/101LARGE", base);
    snprintf(mp4_path, sizeof(mp4_path), "%s/Media/DCIM/100APPLE/ScreenRecording_f42.MP4", base);
    snprintf(jpg_path, sizeof(jpg_path), "%s/Media/DCIM/100APPLE/IMG_0001.JPG", base);
    snprintf(outside_path, sizeof(outside_path), "%s/outside_secret.txt", base);
    snprintf(evil_link, sizeof(evil_link), "%s/Media/DCIM/100APPLE/evil_link", base);
    snprintf(dangling_link, sizeof(dangling_link), "%s/Media/DCIM/100APPLE/dangling_link", base);
    snprintf(intra_link, sizeof(intra_link), "%s/Media/DCIM/100APPLE/intra_link", base);

    CHECK(mkdir(media_dir, 0755) == 0 &&
          mkdir(dcim_dir, 0755) == 0 &&
          mkdir(apple_dir, 0755) == 0 &&
          mkdir(sub_dir, 0755) == 0 &&
          mkdir(large_dir, 0755) == 0,
          "create Media/DCIM/100APPLE, sub_album, 101LARGE");

    /* Write 128 KiB synthetic MP4 + small JPG */
    const size_t mp4_size = 128U * 1024U;
    uint8_t *expected = (uint8_t *)malloc(mp4_size);
    CHECK(expected != NULL, "alloc 128KiB expected MP4 buffer");
    if (expected == NULL) {
        return;
    }
    static const uint8_t ftyp_hdr[16] = {
        0x00, 0x00, 0x00, 0x18, 'f', 't', 'y', 'p', 'm', 'p', '4', '2', 0x00, 0x00, 0x00, 0x00
    };
    memcpy(expected, ftyp_hdr, sizeof(ftyp_hdr));
    for (size_t i = sizeof(ftyp_hdr); i < mp4_size; i++) {
        expected[i] = (uint8_t)((i * 131U + 29U) & 0xFFU);
    }
    FILE *fp = fopen(mp4_path, "wb");
    CHECK(fp != NULL && fwrite(expected, 1, mp4_size, fp) == mp4_size, "write 128KiB MP4");
    if (fp != NULL) {
        fclose(fp);
    }

    fp = fopen(jpg_path, "wb");
    CHECK(fp != NULL && fwrite("\xff\xd8\xff\xe0JPGDATA", 1, 11, fp) == 11, "write IMG_0001.JPG");
    if (fp != NULL) {
        fclose(fp);
    }

    /* Outside secret + 3 symlink flavors inside /DCIM/100APPLE */
    fp = fopen(outside_path, "wb");
    CHECK(fp != NULL && fwrite("TOPSECRET", 1, 9, fp) == 9, "write outside secret");
    if (fp != NULL) {
        fclose(fp);
    }
    CHECK(symlink(outside_path, evil_link) == 0, "create outside-jail symlink");
    CHECK(symlink("does_not_exist_target", dangling_link) == 0, "create dangling symlink");
    CHECK(symlink("IMG_0001.JPG", intra_link) == 0, "create intra-jail symlink");

    /* Populate /DCIM/101LARGE with 3,000 files (~93 KiB NUL-delimited payload > 64 KiB cap!) */
    const int n_large = 3000;
    bool large_created = true;
    for (int i = 0; i < n_large; i++) {
        char fpath[576];
        snprintf(fpath, sizeof(fpath), "%s/ScreenRecording_large_%04d.MP4", large_dir, i);
        int fd = open(fpath, O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (fd < 0) {
            large_created = false;
            break;
        }
        close(fd);
    }
    CHECK(large_created, "create 3000 files in /DCIM/101LARGE (>64 KiB READ_DIR payload)");

    /* Start live Lockdown + AFC bridge on ephemeral loopback ports (iOS 27 profile) */
    vayu_lockdown_policy_t pol = vayu_lockdown_parse_bootargs("vayu_lockdown_f39=1");
    vayu_ld_device_info_t info;
    vayu_ld_device_info_init(&info, true);

    vayu_bridge_server_t srv;
    CHECK(vayu_bridge_start(&srv, &pol, &info, media_dir, 0U, 0U) == 0,
          "start live Lockdown + AFC bridge (iOS 27)");
    CHECK(vayu_probe_stock_lockdownd(srv.ld_port) == VAYU_STOCK_HEALTHY_AFC,
          "probe detects healthy Lockdown StartService(com.apple.afc)");

    char ld_state_dir[512], ld_pr_dir[512], ld_ark[512];
    snprintf(ld_state_dir, sizeof(ld_state_dir), "%s/Lockdown", base);
    snprintf(ld_pr_dir, sizeof(ld_pr_dir), "%s/Lockdown/pair_records", base);
    snprintf(ld_ark, sizeof(ld_ark), "%s/Lockdown/data_ark.plist", base);
    vayu_ensure_lockdown_dir(ld_state_dir);
    struct stat ldst;
    CHECK(stat(ld_pr_dir, &ldst) == 0 && S_ISDIR(ldst.st_mode), "Lockdown pair_records dir created");
    CHECK(stat(ld_ark, &ldst) == 0 && S_ISREG(ldst.st_mode), "Lockdown data_ark.plist created");

    /* Lockdown StartService("com.apple.afc") */
    int lfd = connect_loopback(srv.ld_port);
    CHECK(lfd >= 0, "TCP connect Lockdown");
    char rxml[4096];
    CHECK(ld_rpc(lfd,
        "<plist><dict><key>Request</key><string>StartService</string>"
        "<key>Service</key><string>com.apple.afc</string></dict></plist>",
        rxml, sizeof(rxml)),
        "Lockdown StartService(com.apple.afc)");
    const char *p_tag = strstr(rxml, "<integer>");
    uint16_t afc_port = (p_tag != NULL) ? (uint16_t)atoi(p_tag + 9) : 0U;
    CHECK(afc_port == srv.afc_port, "StartService returned exact dynamic AFC port");
    close(lfd);

    int afd = connect_loopback(afc_port);
    CHECK(afd >= 0, "TCP connect AFC");

    vayu_afc_hdr_t ah;
    uint8_t *ab = NULL;
    size_t alen = 0;
    uint64_t pnum = 1ULL;

    /* --------------------------------------------------------------------
     * A. READ_DIR("/DCIM/100APPLE"): verify this_length == 40 AND
     *    entire_length == 40 + payload_len AND ., .., files, subdir, symlinks
     * -------------------------------------------------------------------- */
    const char *dcim_req = "/DCIM/100APPLE";
    CHECK(afc_rpc(afd, pnum++, VAYU_AFC_OP_READ_DIR, dcim_req, strlen(dcim_req) + 1U,
                  &ah, &ab, &alen),
          "AFC READ_DIR(/DCIM/100APPLE) RPC");
    CHECK(ah.operation == VAYU_AFC_OP_DATA, "READ_DIR op == AFC_OP_DATA");
    CHECK(ah.this_length == VAYU_AFC_HDR_SIZE,
          "F42-01 CRITICAL: READ_DIR ah.this_length == 40 (separate data stage)");
    CHECK(ah.entire_length == (uint64_t)VAYU_AFC_HDR_SIZE + (uint64_t)alen && alen > 0U,
          "F42-01 CRITICAL: READ_DIR ah.entire_length == 40 + payload_len");

    bool saw_dot = false, saw_dotdot = false, saw_mp4 = false, saw_jpg = false;
    bool saw_subdir = false, saw_evil = false, saw_dangling = false, saw_intra = false;
    size_t entry_cnt = 0;
    for (size_t pos = 0; pos < alen; ) {
        const char *e = (const char *)(ab + pos);
        if (strcmp(e, ".") == 0) saw_dot = true;
        else if (strcmp(e, "..") == 0) saw_dotdot = true;
        else if (strcmp(e, "ScreenRecording_f42.MP4") == 0) saw_mp4 = true;
        else if (strcmp(e, "IMG_0001.JPG") == 0) saw_jpg = true;
        else if (strcmp(e, "sub_album") == 0) saw_subdir = true;
        else if (strcmp(e, "evil_link") == 0) saw_evil = true;
        else if (strcmp(e, "dangling_link") == 0) saw_dangling = true;
        else if (strcmp(e, "intra_link") == 0) saw_intra = true;
        entry_cnt++;
        pos += strlen(e) + 1U;
    }
    CHECK(saw_dot && saw_dotdot, "READ_DIR includes '.' and '..'");
    CHECK(saw_mp4 && saw_jpg && saw_subdir, "READ_DIR lists MP4, JPG, and sub_album");
    CHECK(saw_evil && saw_dangling && saw_intra && entry_cnt == 8U,
          "READ_DIR handles directory containing symlinks without failing (8 entries)");
    free(ab);

    /* --------------------------------------------------------------------
     * B. READ_DIR("/DCIM/101LARGE"): >64 KiB payload forcing realloc() growth
     * -------------------------------------------------------------------- */
    const char *large_req = "/DCIM/101LARGE";
    CHECK(afc_rpc(afd, pnum++, VAYU_AFC_OP_READ_DIR, large_req, strlen(large_req) + 1U,
                  &ah, &ab, &alen),
          "AFC READ_DIR(/DCIM/101LARGE) RPC");
    CHECK(ah.operation == VAYU_AFC_OP_DATA, "large READ_DIR op == AFC_OP_DATA");
    CHECK(ah.this_length == VAYU_AFC_HDR_SIZE,
          "F42-01: large READ_DIR ah.this_length == 40");
    CHECK(ah.entire_length == (uint64_t)VAYU_AFC_HDR_SIZE + (uint64_t)alen,
          "F42-01: large READ_DIR ah.entire_length == 40 + payload_len");
    CHECK(alen > 65536U, "large READ_DIR payload > 64 KiB (realloc exercised)");

    size_t large_entries = 0;
    bool saw_first = false, saw_last = false;
    for (size_t pos = 0; pos < alen; ) {
        const char *e = (const char *)(ab + pos);
        if (strcmp(e, "ScreenRecording_large_0000.MP4") == 0) saw_first = true;
        if (strcmp(e, "ScreenRecording_large_2999.MP4") == 0) saw_last = true;
        large_entries++;
        pos += strlen(e) + 1U;
    }
    CHECK(large_entries == (size_t)(n_large + 2) && saw_first && saw_last,
          "large READ_DIR returned all 3000 files + '.' + '..' without truncation");
    free(ab);

    /* --------------------------------------------------------------------
     * C. GET_FILE_INFO (regular file & directory): this_length == 40
     * -------------------------------------------------------------------- */
    const char *file_req = "/DCIM/100APPLE/ScreenRecording_f42.MP4";
    CHECK(afc_rpc(afd, pnum++, VAYU_AFC_OP_GET_FILE_INFO, file_req, strlen(file_req) + 1U,
                  &ah, &ab, &alen),
          "AFC GET_FILE_INFO(MP4) RPC");
    CHECK(ah.operation == VAYU_AFC_OP_DATA, "GET_FILE_INFO op == AFC_OP_DATA");
    CHECK(ah.this_length == VAYU_AFC_HDR_SIZE,
          "F42-01 CRITICAL: GET_FILE_INFO ah.this_length == 40");
    CHECK(ah.entire_length == (uint64_t)VAYU_AFC_HDR_SIZE + (uint64_t)alen && alen > 0U,
          "F42-01 CRITICAL: GET_FILE_INFO ah.entire_length == 40 + payload_len");
    bool saw_size = false, saw_reg = false, saw_mtime = false;
    for (size_t pos = 0; pos < alen; ) {
        const char *k = (const char *)(ab + pos);
        pos += strlen(k) + 1U;
        if (pos >= alen) break;
        const char *v = (const char *)(ab + pos);
        pos += strlen(v) + 1U;
        if (strcmp(k, "st_size") == 0 && strcmp(v, "131072") == 0) saw_size = true;
        if (strcmp(k, "st_ifmt") == 0 && strcmp(v, "S_IFREG") == 0) saw_reg = true;
        if (strcmp(k, "st_mtime") == 0 && strlen(v) > 0U) saw_mtime = true;
    }
    CHECK(saw_size && saw_reg && saw_mtime, "GET_FILE_INFO MP4 has st_size=131072, S_IFREG, st_mtime");
    free(ab);

    const char *sub_req = "/DCIM/100APPLE/sub_album";
    CHECK(afc_rpc(afd, pnum++, VAYU_AFC_OP_GET_FILE_INFO, sub_req, strlen(sub_req) + 1U,
                  &ah, &ab, &alen),
          "AFC GET_FILE_INFO(sub_album) RPC");
    CHECK(ah.operation == VAYU_AFC_OP_DATA &&
          ah.this_length == VAYU_AFC_HDR_SIZE &&
          ah.entire_length == (uint64_t)VAYU_AFC_HDR_SIZE + (uint64_t)alen,
          "F42-01: GET_FILE_INFO(dir) this_length == 40, entire_length == 40 + payload_len");
    bool saw_dir_ifmt = false;
    for (size_t pos = 0; pos < alen; ) {
        const char *k = (const char *)(ab + pos);
        pos += strlen(k) + 1U;
        if (pos >= alen) break;
        const char *v = (const char *)(ab + pos);
        pos += strlen(v) + 1U;
        if (strcmp(k, "st_ifmt") == 0 && strcmp(v, "S_IFDIR") == 0) saw_dir_ifmt = true;
    }
    CHECK(saw_dir_ifmt, "GET_FILE_INFO(sub_album) reports S_IFDIR");
    free(ab);

    /* --------------------------------------------------------------------
     * D. GET_DEV_INFO: verify this_length == 40, entire_length == 40 + payload_len
     * -------------------------------------------------------------------- */
    CHECK(afc_rpc(afd, pnum++, VAYU_AFC_OP_GET_DEV_INFO, NULL, 0U,
                  &ah, &ab, &alen),
          "AFC GET_DEV_INFO RPC");
    CHECK(ah.operation == VAYU_AFC_OP_DATA, "GET_DEV_INFO op == AFC_OP_DATA");
    CHECK(ah.this_length == VAYU_AFC_HDR_SIZE,
          "F42-01 CRITICAL: GET_DEV_INFO ah.this_length == 40");
    CHECK(ah.entire_length == (uint64_t)VAYU_AFC_HDR_SIZE + (uint64_t)alen && alen > 0U,
          "F42-01 CRITICAL: GET_DEV_INFO ah.entire_length == 40 + payload_len");
    bool saw_model = false, saw_bsz = false, saw_total = false, saw_free = false;
    for (size_t pos = 0; pos < alen; ) {
        const char *k = (const char *)(ab + pos);
        pos += strlen(k) + 1U;
        if (pos >= alen) break;
        const char *v = (const char *)(ab + pos);
        pos += strlen(v) + 1U;
        if (strcmp(k, "Model") == 0 && strcmp(v, "iPhone17,1") == 0) saw_model = true;
        if (strcmp(k, "FSBlockSize") == 0 && strlen(v) > 0U) saw_bsz = true;
        if (strcmp(k, "FSTotalBytes") == 0 && strlen(v) > 0U) saw_total = true;
        if (strcmp(k, "FSFreeBytes") == 0 && strlen(v) > 0U) saw_free = true;
    }
    CHECK(saw_model && saw_bsz && saw_total && saw_free,
          "GET_DEV_INFO has Model=iPhone17,1 + FSBlockSize/FSTotalBytes/FSFreeBytes");
    free(ab);

    /* --------------------------------------------------------------------
     * E. FILE_OPEN + FILE_READ (chunks + EOF) + FILE_CLOSE: this_length == 40
     * -------------------------------------------------------------------- */
    uint8_t open_req[128];
    vayu_afc_le64_enc(VAYU_AFC_FOPEN_RDONLY, open_req);
    size_t fl = strlen(file_req) + 1U;
    memcpy(open_req + 8U, file_req, fl);
    CHECK(afc_rpc(afd, pnum++, VAYU_AFC_OP_FILE_OPEN, open_req, 8U + fl, &ah, &ab, &alen) &&
          ah.operation == VAYU_AFC_OP_FILE_OPEN_RES &&
          ah.this_length == 48ULL && ah.entire_length == 48ULL && alen == 8U,
          "FILE_OPEN returns handle in header payload (this_length=48)");
    uint64_t handle = vayu_afc_le64_dec(ab);
    free(ab);

    uint8_t *got = (uint8_t *)malloc(mp4_size);
    CHECK(got != NULL, "alloc readback buffer");
    size_t total_read = 0;
    size_t chunks = 0;
    while (got != NULL) {
        uint8_t rreq[16];
        vayu_afc_le64_enc(handle, rreq);
        vayu_afc_le64_enc(32768ULL, rreq + 8U);
        CHECK(afc_rpc(afd, pnum++, VAYU_AFC_OP_FILE_READ, rreq, sizeof(rreq), &ah, &ab, &alen) &&
              ah.operation == VAYU_AFC_OP_DATA &&
              ah.this_length == VAYU_AFC_HDR_SIZE &&
              ah.entire_length == (uint64_t)VAYU_AFC_HDR_SIZE + (uint64_t)alen,
              "F42-01: FILE_READ ah.this_length == 40, entire_length == 40 + chunk_len");
        if (alen == 0U) {
            free(ab);
            break;
        }
        CHECK(total_read + alen <= mp4_size, "FILE_READ bounded");
        memcpy(got + total_read, ab, alen);
        total_read += alen;
        chunks++;
        free(ab);
    }
    CHECK(chunks == 4U && total_read == mp4_size && memcmp(got, expected, mp4_size) == 0,
          "128 KiB MP4 FILE_READ matches byte-for-byte in 4x32KiB chunks + EOF");
    free(got);

    uint8_t creq[8];
    vayu_afc_le64_enc(handle, creq);
    CHECK(afc_rpc(afd, pnum++, VAYU_AFC_OP_FILE_CLOSE, creq, sizeof(creq), &ah, &ab, &alen) &&
          ah.operation == VAYU_AFC_OP_STATUS && alen == 8U &&
          vayu_afc_le64_dec(ab) == VAYU_AFC_E_SUCCESS,
          "FILE_CLOSE -> SUCCESS (0)");
    free(ab);

    /* --------------------------------------------------------------------
     * F. Error code parity & security jail enforcement (8, 9, 10, 12)
     * -------------------------------------------------------------------- */
    const char *missing_req = "/DCIM/100APPLE/NO_SUCH_FILE.MP4";
    CHECK(afc_rpc(afd, pnum++, VAYU_AFC_OP_GET_FILE_INFO, missing_req, strlen(missing_req) + 1U,
                  &ah, &ab, &alen) &&
          ah.operation == VAYU_AFC_OP_STATUS && alen == 8U &&
          vayu_afc_le64_dec(ab) == VAYU_AFC_E_OBJECT_NOT_FOUND,
          "missing file -> OBJECT_NOT_FOUND (8)");
    free(ab);

    vayu_afc_le64_enc(VAYU_AFC_FOPEN_RDONLY, open_req);
    size_t sl = strlen(sub_req) + 1U;
    memcpy(open_req + 8U, sub_req, sl);
    CHECK(afc_rpc(afd, pnum++, VAYU_AFC_OP_FILE_OPEN, open_req, 8U + sl, &ah, &ab, &alen) &&
          ah.operation == VAYU_AFC_OP_STATUS && alen == 8U &&
          vayu_afc_le64_dec(ab) == VAYU_AFC_E_OBJECT_IS_DIR,
          "FILE_OPEN(dir) -> OBJECT_IS_DIR (9)");
    free(ab);

    const char *denied_paths[] = {
        "/DCIM/100APPLE/evil_link",
        "/DCIM/100APPLE/dangling_link",
        "/DCIM/100APPLE/intra_link",
        "../../etc/passwd"
    };
    for (size_t i = 0; i < sizeof(denied_paths) / sizeof(denied_paths[0]); i++) {
        size_t dl = strlen(denied_paths[i]) + 1U;
        CHECK(afc_rpc(afd, pnum++, VAYU_AFC_OP_GET_FILE_INFO, denied_paths[i], dl,
                      &ah, &ab, &alen) &&
              ah.operation == VAYU_AFC_OP_STATUS && alen == 8U &&
              vayu_afc_le64_dec(ab) == VAYU_AFC_E_PERM_DENIED,
              "symlink/traversal GET_FILE_INFO -> PERM_DENIED (10)");
        free(ab);
    }

    /* Unsupported op -> OP_NOT_SUPPORTED (12) */
    CHECK(afc_rpc(afd, pnum++, 0x00000099ULL, NULL, 0U, &ah, &ab, &alen) &&
          ah.operation == VAYU_AFC_OP_STATUS && alen == 8U &&
          vayu_afc_le64_dec(ab) == VAYU_AFC_E_OP_NOT_SUPPORTED,
          "unsupported op -> OP_NOT_SUPPORTED (12)");
    free(ab);

    close(afd);
    uint16_t closed_port = srv.ld_port;
    vayu_bridge_stop(&srv);
    CHECK(vayu_probe_stock_lockdownd(closed_port) == VAYU_STOCK_UNBOUND,
          "probe sees UNBOUND after clean bridge stop");

    /* Cleanup temp tree */
    free(expected);
    unlink(ld_ark);
    rmdir(ld_pr_dir);
    rmdir(ld_state_dir);
    for (int i = 0; i < n_large; i++) {
        char fpath[576];
        snprintf(fpath, sizeof(fpath), "%s/ScreenRecording_large_%04d.MP4", large_dir, i);
        unlink(fpath);
    }
    rmdir(large_dir);
    unlink(evil_link);
    unlink(dangling_link);
    unlink(intra_link);
    unlink(mp4_path);
    unlink(jpg_path);
    unlink(outside_path);
    rmdir(sub_dir);
    rmdir(apple_dir);
    rmdir(dcim_dir);
    rmdir(media_dir);
    rmdir(base);
}

int
main(void)
{
    signal(SIGPIPE, SIG_IGN);
    test_bootargs_and_error_codes();
    test_lockdown_and_jail();
    test_f42_01_live_afc_wire_and_large_dir();

    printf("f42_01_afc tests: %d passed, %d failed\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
