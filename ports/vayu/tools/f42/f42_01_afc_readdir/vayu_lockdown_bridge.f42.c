/*
 * vayu_lockdown_bridge.c -- HakiOS device-side Apple Lockdown + AFC v1 daemon/shim.
 *
 * Strictly gated behind boot-arg: vayu_lockdown_f39=1 (default 0).
 * Compiles cleanly for:
 *   - iOS 16.5 arm64   (xcrun clang -arch arm64 ...)
 *   - iOS 27   arm64e  (xcrun clang -arch arm64e -fno-ptrauth-returns ...)
 *   - Linux/macOS host (cc -std=c11 -Wall -Wextra -Werror -pthread ...)
 *
 * Behavior when vayu_lockdown_f39=1:
 *   1. Probes 127.0.0.1:62078 to see if stock /usr/libexec/lockdownd is already
 *      serving StartService("com.apple.afc") cleanly.
 *   2. If stock lockdownd is healthy and returns a valid AFC port, stays passive.
 *   3. Otherwise, serves genuine Apple Lockdown XML-plist protocol on
 *      127.0.0.1:62078 + real Apple AFC v1 (CFA6LPAA) on a dynamic loopback port,
 *      strictly root-jailed to /var/mobile/Media (zero traversal, zero symlink
 *      escape, read-only by default).
 */
#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#endif

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

#include "vayu_lockdown_f39_logic.h"

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define VAYU_AFC_MAX_HANDLES 64U

typedef struct vayu_bridge_server {
    vayu_lockdown_policy_t policy;
    vayu_ld_device_info_t info;
    char root_real[PATH_MAX];
    int ld_listen_fd;
    int afc_listen_fd;
    uint16_t ld_port;
    uint16_t afc_port;
    atomic_bool stop;
    pthread_t afc_accept_thr;
    pthread_t ld_accept_thr;
    bool afc_thr_started;
    bool ld_thr_started;
} vayu_bridge_server_t;

/* ============================================================================
 * Socket I/O Helpers
 * ============================================================================ */

static bool
vayu_read_exact(int fd, void *buf, size_t len)
{
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < len) {
        ssize_t r = recv(fd, p + got, len - got, 0);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (r == 0) {
            return false;
        }
        got += (size_t)r;
    }
    return true;
}

static bool
vayu_write_exact(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        int flags = 0;
#ifdef MSG_NOSIGNAL
        flags = MSG_NOSIGNAL;
#endif
        ssize_t w = send(fd, p + sent, len - sent, flags);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (w == 0) {
            return false;
        }
        sent += (size_t)w;
    }
    return true;
}

static int
vayu_bind_loopback(uint16_t port, uint16_t *actual_port_out)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    if (listen(fd, 16) != 0) {
        close(fd);
        return -1;
    }

    if (actual_port_out != NULL) {
        struct sockaddr_in bound;
        socklen_t blen = sizeof(bound);
        if (getsockname(fd, (struct sockaddr *)&bound, &blen) != 0) {
            close(fd);
            return -1;
        }
        *actual_port_out = ntohs(bound.sin_port);
    }
    return fd;
}

/* ============================================================================
 * Runtime Jail & Symlink Verification
 * ============================================================================ */

/*
 * Resolve an untrusted AFC path strictly inside `root_real`.
 * Returns:
 *   0  on success (resolved realpath written to `out_real`)
 *  -1  if path syntax is illegal / traversal / symlink escapes root (PERM_DENIED)
 *  -2  if target does not exist (OBJECT_NOT_FOUND)
 */
static int
vayu_afc_resolve_jailed(const char *root_real,
                        const char *req_path,
                        size_t req_len,
                        char out_real[PATH_MAX])
{
    char cand[PATH_MAX];
    if (!vayu_afc_jail_canonicalize(root_real, req_path, req_len, cand, sizeof(cand))) {
        return -1;
    }

    /* Check lstat first so broken symlinks or symlink-escape attempts fail explicitly */
    struct stat lst;
    if (lstat(cand, &lst) != 0) {
        if (errno == ENOENT || errno == ENOTDIR) {
            return -2;
        }
        return -1;
    }

    char resolved[PATH_MAX];
    if (realpath(cand, resolved) == NULL) {
        /* If lstat saw a symlink whose target does not exist, treat as PERM_DENIED */
        if (S_ISLNK(lst.st_mode)) {
            return -1;
        }
        return (errno == ENOENT) ? -2 : -1;
    }

    if (!vayu_afc_is_within_root(root_real, resolved)) {
        return -1; /* symlink escape blocked! */
    }

    /* Also forbid symlinks anywhere along the suffix if pointing outside or even inside
     * to prevent TOCTOU races; if it's a symlink inside root, still disallow O_NOFOLLOW mismatch. */
    if (S_ISLNK(lst.st_mode)) {
        return -1;
    }

    snprintf(out_real, PATH_MAX, "%s", resolved);
    return 0;
}

/* ============================================================================
 * AFC v1 (CFA6LPAA) Connection Worker
 * ============================================================================ */

typedef struct vayu_afc_conn_ctx {
    vayu_bridge_server_t *srv;
    int fd;
} vayu_afc_conn_ctx_t;

static bool
vayu_afc_send_status(int fd, uint64_t pkt_num, uint64_t code)
{
    uint8_t resp[48];
    vayu_afc_build_status(pkt_num, code, resp);
    return vayu_write_exact(fd, resp, sizeof(resp));
}

static bool
vayu_afc_send_data_pkt(int fd, uint64_t pkt_num,
                       const uint8_t *payload, size_t payload_len,
                       bool separate_data_stage)
{
    uint8_t hdr_bytes[VAYU_AFC_HDR_SIZE];
    vayu_afc_hdr_t h;
    h.magic = VAYU_AFC_MAGIC_U64;
    h.entire_length = (uint64_t)VAYU_AFC_HDR_SIZE + (uint64_t)payload_len;
    h.this_length = separate_data_stage ? (uint64_t)VAYU_AFC_HDR_SIZE : h.entire_length;
    h.packet_num = pkt_num;
    h.operation = VAYU_AFC_OP_DATA;
    vayu_afc_hdr_encode(&h, hdr_bytes);

    if (!vayu_write_exact(fd, hdr_bytes, sizeof(hdr_bytes))) {
        return false;
    }
    if (payload_len > 0U && !vayu_write_exact(fd, payload, payload_len)) {
        return false;
    }
    return true;
}

static uint64_t
vayu_stat_mtime_ns(const struct stat *st)
{
#if defined(__APPLE__)
    return (uint64_t)st->st_mtimespec.tv_sec * 1000000000ULL +
           (uint64_t)st->st_mtimespec.tv_nsec;
#else
    return (uint64_t)st->st_mtim.tv_sec * 1000000000ULL +
           (uint64_t)st->st_mtim.tv_nsec;
#endif
}

static void *
vayu_afc_conn_worker(void *arg)
{
    vayu_afc_conn_ctx_t *ctx = (vayu_afc_conn_ctx_t *)arg;
    vayu_bridge_server_t *srv = ctx->srv;
    int fd = ctx->fd;
    free(ctx);

    int handles[VAYU_AFC_MAX_HANDLES];
    for (size_t i = 0; i < VAYU_AFC_MAX_HANDLES; i++) {
        handles[i] = -1;
    }

    uint8_t hdr_raw[VAYU_AFC_HDR_SIZE];
    while (!atomic_load(&srv->stop)) {
        if (!vayu_read_exact(fd, hdr_raw, sizeof(hdr_raw))) {
            break;
        }
        vayu_afc_hdr_t h;
        if (!vayu_afc_hdr_decode(hdr_raw, &h, VAYU_AFC_MAX_PACKET_SIZE)) {
            (void)vayu_afc_send_status(fd, 0ULL, VAYU_AFC_E_UNKNOWN_HEADER);
            break;
        }
        size_t body_len = (size_t)(h.entire_length - VAYU_AFC_HDR_SIZE);
        uint8_t *body = NULL;
        if (body_len > 0U) {
            body = (uint8_t *)malloc(body_len);
            if (body == NULL) {
                (void)vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_NO_RESOURCES);
                break;
            }
            if (!vayu_read_exact(fd, body, body_len)) {
                free(body);
                break;
            }
        }

        bool ok = true;
        switch (h.operation) {
        case VAYU_AFC_OP_READ_DIR: {
            const char *rpath = NULL;
            size_t rlen = 0;
            char resolved[PATH_MAX];
            if (!vayu_afc_extract_path(body, body_len, &rpath, &rlen)) {
                ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_PERM_DENIED);
                break;
            }
            int rc = vayu_afc_resolve_jailed(srv->root_real, rpath, rlen, resolved);
            if (rc == -1) {
                ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_PERM_DENIED);
                break;
            }
            if (rc == -2) {
                ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_OBJECT_NOT_FOUND);
                break;
            }
            int dfd = open(resolved, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
            if (dfd < 0) {
                ok = vayu_afc_send_status(fd, h.packet_num,
                    (errno == ENOENT) ? VAYU_AFC_E_OBJECT_NOT_FOUND : VAYU_AFC_E_PERM_DENIED);
                break;
            }
            DIR *dir = fdopendir(dfd);
            if (dir == NULL) {
                close(dfd);
                ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_IO_ERROR);
                break;
            }
            const size_t max_payload =
                (size_t)VAYU_AFC_MAX_PACKET_SIZE - (size_t)VAYU_AFC_HDR_SIZE;
            size_t cap = 65536U;
            size_t pos = 0U;
            uint8_t *out = (uint8_t *)malloc(cap);
            if (out == NULL) {
                closedir(dir);
                ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_NO_RESOURCES);
                break;
            }
            bool oom = false;
            struct dirent *de;
            while ((de = readdir(dir)) != NULL) {
                size_t nlen = strlen(de->d_name) + 1U;
                if (nlen > max_payload - pos) {
                    break;
                }
                if (pos + nlen > cap) {
                    size_t ncap = cap;
                    while (ncap < pos + nlen) {
                        if (ncap >= max_payload / 2U) {
                            ncap = max_payload;
                            break;
                        }
                        ncap *= 2U;
                    }
                    uint8_t *tmp = (uint8_t *)realloc(out, ncap);
                    if (tmp == NULL) {
                        oom = true;
                        break;
                    }
                    out = tmp;
                    cap = ncap;
                }
                (void)vayu_afc_dirent_append(out, cap, &pos, de->d_name);
            }
            closedir(dir);
            if (oom) {
                ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_NO_RESOURCES);
            } else {
                /* F42-01: Apple AFC READ_DIR uses separate data stage (this_length=40) */
                ok = vayu_afc_send_data_pkt(fd, h.packet_num, out, pos, true);
            }
            free(out);
            break;
        }

        case VAYU_AFC_OP_GET_FILE_INFO: {
            const char *rpath = NULL;
            size_t rlen = 0;
            char resolved[PATH_MAX];
            if (!vayu_afc_extract_path(body, body_len, &rpath, &rlen)) {
                ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_PERM_DENIED);
                break;
            }
            int rc = vayu_afc_resolve_jailed(srv->root_real, rpath, rlen, resolved);
            if (rc == -1) {
                ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_PERM_DENIED);
                break;
            }
            if (rc == -2) {
                ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_OBJECT_NOT_FOUND);
                break;
            }
            struct stat st;
            if (lstat(resolved, &st) != 0) {
                ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_OBJECT_NOT_FOUND);
                break;
            }
            uint8_t kv[512];
            size_t pos = 0;
            char num[64];
            const char *ifmt = "S_IFREG";
            if (S_ISDIR(st.st_mode)) {
                ifmt = "S_IFDIR";
            } else if (S_ISLNK(st.st_mode)) {
                ifmt = "S_IFLNK";
            }
            snprintf(num, sizeof(num), "%llu", (unsigned long long)st.st_size);
            (void)vayu_afc_kv_append(kv, sizeof(kv), &pos, "st_size", num);
            snprintf(num, sizeof(num), "%llu", (unsigned long long)st.st_blocks);
            (void)vayu_afc_kv_append(kv, sizeof(kv), &pos, "st_blocks", num);
            snprintf(num, sizeof(num), "%llu", (unsigned long long)st.st_nlink);
            (void)vayu_afc_kv_append(kv, sizeof(kv), &pos, "st_nlink", num);
            (void)vayu_afc_kv_append(kv, sizeof(kv), &pos, "st_ifmt", ifmt);
            uint64_t mtime_ns = vayu_stat_mtime_ns(&st);
            snprintf(num, sizeof(num), "%llu", (unsigned long long)mtime_ns);
            (void)vayu_afc_kv_append(kv, sizeof(kv), &pos, "st_mtime", num);
            (void)vayu_afc_kv_append(kv, sizeof(kv), &pos, "st_birthtime", num);
            /* F42-01: Apple AFC GET_FILE_INFO uses separate data stage (this_length=40) */
            ok = vayu_afc_send_data_pkt(fd, h.packet_num, kv, pos, true);
            break;
        }

        case VAYU_AFC_OP_GET_DEV_INFO: {
            uint8_t kv[512];
            size_t pos = 0;
            char num[64];
            struct statvfs sv;
            uint64_t bsz = 4096ULL, total = 0ULL, freeb = 0ULL;
            if (statvfs(srv->root_real, &sv) == 0) {
                bsz = (uint64_t)(sv.f_frsize ? sv.f_frsize : sv.f_bsize);
                total = (uint64_t)sv.f_blocks * bsz;
                freeb = (uint64_t)sv.f_bavail * bsz;
            }
            (void)vayu_afc_kv_append(kv, sizeof(kv), &pos, "Model", srv->info.product_type);
            snprintf(num, sizeof(num), "%llu", (unsigned long long)freeb);
            (void)vayu_afc_kv_append(kv, sizeof(kv), &pos, "FSFreeBytes", num);
            snprintf(num, sizeof(num), "%llu", (unsigned long long)total);
            (void)vayu_afc_kv_append(kv, sizeof(kv), &pos, "FSTotalBytes", num);
            snprintf(num, sizeof(num), "%llu", (unsigned long long)bsz);
            (void)vayu_afc_kv_append(kv, sizeof(kv), &pos, "FSBlockSize", num);
            /* F42-01: Apple AFC GET_DEV_INFO uses separate data stage (this_length=40) */
            ok = vayu_afc_send_data_pkt(fd, h.packet_num, kv, pos, true);
            break;
        }

        case VAYU_AFC_OP_FILE_OPEN: {
            uint64_t mode = 0;
            const char *rpath = NULL;
            size_t rlen = 0;
            if (!vayu_afc_parse_open_req(body, body_len, &mode, &rpath, &rlen)) {
                ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_PERM_DENIED);
                break;
            }
            if (mode != VAYU_AFC_FOPEN_RDONLY) {
                /* Strict read-only policy for /var/mobile/Media export */
                ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_PERM_DENIED);
                break;
            }
            char resolved[PATH_MAX];
            int rc = vayu_afc_resolve_jailed(srv->root_real, rpath, rlen, resolved);
            if (rc == -1) {
                ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_PERM_DENIED);
                break;
            }
            if (rc == -2) {
                ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_OBJECT_NOT_FOUND);
                break;
            }
            size_t slot = VAYU_AFC_MAX_HANDLES;
            for (size_t i = 0; i < VAYU_AFC_MAX_HANDLES; i++) {
                if (handles[i] < 0) {
                    slot = i;
                    break;
                }
            }
            if (slot == VAYU_AFC_MAX_HANDLES) {
                ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_NO_RESOURCES);
                break;
            }
            int ffd = open(resolved, O_RDONLY | O_NOFOLLOW);
            if (ffd < 0) {
                ok = vayu_afc_send_status(fd, h.packet_num,
                    (errno == ENOENT) ? VAYU_AFC_E_OBJECT_NOT_FOUND : VAYU_AFC_E_PERM_DENIED);
                break;
            }
            struct stat st;
            if (fstat(ffd, &st) != 0 || !S_ISREG(st.st_mode)) {
                close(ffd);
                ok = vayu_afc_send_status(fd, h.packet_num,
                    S_ISDIR(st.st_mode) ? VAYU_AFC_E_OBJECT_IS_DIR : VAYU_AFC_E_PERM_DENIED);
                break;
            }
            handles[slot] = ffd;
            uint8_t resp[48];
            vayu_afc_build_open_res(h.packet_num, (uint64_t)(slot + 1U), resp);
            ok = vayu_write_exact(fd, resp, sizeof(resp));
            break;
        }

        case VAYU_AFC_OP_FILE_READ: {
            uint64_t handle = 0, req_len = 0;
            if (!vayu_afc_parse_read_req(body, body_len, &handle, &req_len) ||
                handle == 0ULL || handle > VAYU_AFC_MAX_HANDLES ||
                handles[handle - 1U] < 0) {
                ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_INVALID_ARG);
                break;
            }
            size_t to_read = (req_len > VAYU_AFC_MAX_READ_CHUNK)
                ? (size_t)VAYU_AFC_MAX_READ_CHUNK : (size_t)req_len;
            uint8_t *rbuf = (to_read > 0U) ? (uint8_t *)malloc(to_read) : NULL;
            if (to_read > 0U && rbuf == NULL) {
                ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_NO_RESOURCES);
                break;
            }
            ssize_t n = 0;
            if (to_read > 0U) {
                do {
                    n = read(handles[handle - 1U], rbuf, to_read);
                } while (n < 0 && errno == EINTR);
            }
            if (n < 0) {
                free(rbuf);
                ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_READ_ERROR);
                break;
            }
            /* Apple AFC FILE_READ uses this_length=40, entire_length=40+n */
            ok = vayu_afc_send_data_pkt(fd, h.packet_num, rbuf, (size_t)n, true);
            free(rbuf);
            break;
        }

        case VAYU_AFC_OP_FILE_SEEK: {
            uint64_t handle = 0, whence = 0;
            int64_t off = 0;
            if (!vayu_afc_parse_seek_req(body, body_len, &handle, &whence, &off) ||
                handle == 0ULL || handle > VAYU_AFC_MAX_HANDLES ||
                handles[handle - 1U] < 0) {
                ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_INVALID_ARG);
                break;
            }
            int sw = (whence == 0ULL) ? SEEK_SET : (whence == 1ULL) ? SEEK_CUR : SEEK_END;
            if (lseek(handles[handle - 1U], (off_t)off, sw) == (off_t)-1) {
                ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_INVALID_ARG);
            } else {
                ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_SUCCESS);
            }
            break;
        }

        case VAYU_AFC_OP_FILE_TELL: {
            uint64_t handle = 0;
            if (!vayu_afc_parse_close_req(body, body_len, &handle) ||
                handle == 0ULL || handle > VAYU_AFC_MAX_HANDLES ||
                handles[handle - 1U] < 0) {
                ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_INVALID_ARG);
                break;
            }
            off_t cur = lseek(handles[handle - 1U], 0, SEEK_CUR);
            if (cur < 0) {
                ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_IO_ERROR);
            } else {
                uint8_t resp[48];
                vayu_afc_build_tell_res(h.packet_num, (uint64_t)cur, resp);
                ok = vayu_write_exact(fd, resp, sizeof(resp));
            }
            break;
        }

        case VAYU_AFC_OP_FILE_CLOSE: {
            uint64_t handle = 0;
            if (!vayu_afc_parse_close_req(body, body_len, &handle) ||
                handle == 0ULL || handle > VAYU_AFC_MAX_HANDLES ||
                handles[handle - 1U] < 0) {
                ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_INVALID_ARG);
                break;
            }
            close(handles[handle - 1U]);
            handles[handle - 1U] = -1;
            ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_SUCCESS);
            break;
        }

        default:
            ok = vayu_afc_send_status(fd, h.packet_num, VAYU_AFC_E_OP_NOT_SUPPORTED);
            break;
        }

        free(body);
        if (!ok) {
            break;
        }
    }

    for (size_t i = 0; i < VAYU_AFC_MAX_HANDLES; i++) {
        if (handles[i] >= 0) {
            close(handles[i]);
        }
    }
    close(fd);
    return NULL;
}

static void *
vayu_afc_accept_loop(void *arg)
{
    vayu_bridge_server_t *srv = (vayu_bridge_server_t *)arg;
    while (!atomic_load(&srv->stop)) {
        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        int cfd = accept(srv->afc_listen_fd, (struct sockaddr *)&peer, &plen);
        if (cfd < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        int one = 1;
        (void)setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        vayu_afc_conn_ctx_t *ctx = (vayu_afc_conn_ctx_t *)malloc(sizeof(*ctx));
        if (ctx == NULL) {
            close(cfd);
            continue;
        }
        ctx->srv = srv;
        ctx->fd = cfd;
        pthread_t tid;
        if (pthread_create(&tid, NULL, vayu_afc_conn_worker, ctx) == 0) {
            pthread_detach(tid);
        } else {
            free(ctx);
            close(cfd);
        }
    }
    return NULL;
}

/* ============================================================================
 * Lockdown XML-Plist Connection Worker (127.0.0.1:62078)
 * ============================================================================ */

typedef struct vayu_ld_conn_ctx {
    vayu_bridge_server_t *srv;
    int fd;
} vayu_ld_conn_ctx_t;

static void *
vayu_ld_conn_worker(void *arg)
{
    vayu_ld_conn_ctx_t *ctx = (vayu_ld_conn_ctx_t *)arg;
    vayu_bridge_server_t *srv = ctx->srv;
    int fd = ctx->fd;
    free(ctx);

    vayu_ld_session_t sess;
    memset(&sess, 0, sizeof(sess));

    uint8_t hdr[4];
    char resp_xml[8192];
    uint8_t resp_frame[8196];

    while (!atomic_load(&srv->stop)) {
        if (!vayu_read_exact(fd, hdr, sizeof(hdr))) {
            break;
        }
        uint32_t req_len = 0;
        if (!vayu_ld_frame_decode_len(hdr, &req_len)) {
            break;
        }
        char *req_xml = (char *)malloc((size_t)req_len + 1U);
        if (req_xml == NULL) {
            break;
        }
        if (!vayu_read_exact(fd, req_xml, (size_t)req_len)) {
            free(req_xml);
            break;
        }
        req_xml[req_len] = '\0';

        vayu_ld_request_t req;
        bool parsed = vayu_ld_parse_request(req_xml, (size_t)req_len, &req);
        free(req_xml);
        if (!parsed) {
            memset(&req, 0, sizeof(req));
            req.type = VAYU_LD_REQ_UNKNOWN;
        }

        size_t resp_len = 0;
        if (!vayu_ld_handle_request(&req, &sess, &srv->info, srv->afc_port,
                                    resp_xml, sizeof(resp_xml), &resp_len)) {
            break;
        }
        size_t frame_len = vayu_ld_frame_encode(resp_xml, resp_len,
                                                resp_frame, sizeof(resp_frame));
        if (frame_len == 0U || !vayu_write_exact(fd, resp_frame, frame_len)) {
            break;
        }
    }

    close(fd);
    return NULL;
}

static void *
vayu_ld_accept_loop(void *arg)
{
    vayu_bridge_server_t *srv = (vayu_bridge_server_t *)arg;
    while (!atomic_load(&srv->stop)) {
        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        int cfd = accept(srv->ld_listen_fd, (struct sockaddr *)&peer, &plen);
        if (cfd < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        int one = 1;
        (void)setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        vayu_ld_conn_ctx_t *ctx = (vayu_ld_conn_ctx_t *)malloc(sizeof(*ctx));
        if (ctx == NULL) {
            close(cfd);
            continue;
        }
        ctx->srv = srv;
        ctx->fd = cfd;
        pthread_t tid;
        if (pthread_create(&tid, NULL, vayu_ld_conn_worker, ctx) == 0) {
            pthread_detach(tid);
        } else {
            free(ctx);
            close(cfd);
        }
    }
    return NULL;
}

/* ============================================================================
 * Stock lockdownd Probe (check before binding 127.0.0.1:62078)
 * ============================================================================ */

typedef enum vayu_stock_probe_res {
    VAYU_STOCK_UNBOUND = 0,       /* Nothing listening on 62078 */
    VAYU_STOCK_HEALTHY_AFC = 1,   /* Stock lockdownd answered StartService(afc) with Port */
    VAYU_STOCK_NO_SEP_OR_ERR = 2  /* Stock listening but failed StartService(afc) */
} vayu_stock_probe_res_t;

static vayu_stock_probe_res_t
vayu_probe_stock_lockdownd(uint16_t port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return VAYU_STOCK_UNBOUND;
    }
    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 500000; /* 500 ms */
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return VAYU_STOCK_UNBOUND;
    }

    static const char start_afc_xml[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<plist version=\"1.0\"><dict>"
        "<key>Request</key><string>StartService</string>"
        "<key>Service</key><string>com.apple.afc</string>"
        "</dict></plist>\n";

    uint8_t frame[512];
    size_t flen = vayu_ld_frame_encode(start_afc_xml, sizeof(start_afc_xml) - 1U,
                                       frame, sizeof(frame));
    if (flen == 0U || !vayu_write_exact(fd, frame, flen)) {
        close(fd);
        return VAYU_STOCK_NO_SEP_OR_ERR;
    }

    uint8_t rhdr[4];
    uint32_t rlen = 0;
    if (!vayu_read_exact(fd, rhdr, sizeof(rhdr)) || !vayu_ld_frame_decode_len(rhdr, &rlen) ||
        rlen > 16384U) {
        close(fd);
        return VAYU_STOCK_NO_SEP_OR_ERR;
    }
    char *rxml = (char *)malloc((size_t)rlen + 1U);
    if (rxml == NULL) {
        close(fd);
        return VAYU_STOCK_NO_SEP_OR_ERR;
    }
    bool got = vayu_read_exact(fd, rxml, (size_t)rlen);
    close(fd);
    if (!got) {
        free(rxml);
        return VAYU_STOCK_NO_SEP_OR_ERR;
    }
    rxml[rlen] = '\0';

    bool has_port = (vayu_ld_find_key_value(rxml, (size_t)rlen, "Port") != NULL);
    bool has_err = (vayu_ld_find_key_value(rxml, (size_t)rlen, "Error") != NULL);
    free(rxml);

    return (has_port && !has_err) ? VAYU_STOCK_HEALTHY_AFC : VAYU_STOCK_NO_SEP_OR_ERR;
}

/* ============================================================================
 * Server Lifecycle API (shared by main() and ASan/UBSan test harness)
 * ============================================================================ */

static void
vayu_load_usb_serial_udid(vayu_ld_device_info_t *info, const char *bootargs)
{
    if (info == NULL) {
        return;
    }
    char cand[64];
    /* 1. Explicit boot-arg vayu_usb_serial= or vayu_udid= (shared with M01 USB gadget) */
    if (bootargs != NULL) {
        if (vayu_ld_bootarg_str(bootargs, "vayu_usb_serial", cand, sizeof(cand)) &&
            vayu_ld_is_valid_udid40(cand)) {
            snprintf(info->unique_device_id, sizeof(info->unique_device_id), "%s", cand);
            return;
        }
        if (vayu_ld_bootarg_str(bootargs, "vayu_udid", cand, sizeof(cand)) &&
            vayu_ld_is_valid_udid40(cand)) {
            snprintf(info->unique_device_id, sizeof(info->unique_device_id), "%s", cand);
            return;
        }
    }
#if defined(__APPLE__)
    /* 2. Kernel sysctl exported by M01 USB gadget if present */
    size_t sz = sizeof(cand) - 1U;
    if (sysctlbyname("kern.vayu_usb_serial", cand, &sz, NULL, 0) == 0 && sz > 0U) {
        cand[sz < sizeof(cand) ? sz : sizeof(cand) - 1U] = '\0';
        while (sz > 0U && (cand[sz - 1U] == '\n' || cand[sz - 1U] == '\r' || cand[sz - 1U] == '\0')) {
            cand[--sz] = '\0';
        }
        if (vayu_ld_is_valid_udid40(cand)) {
            snprintf(info->unique_device_id, sizeof(info->unique_device_id), "%s", cand);
            return;
        }
    }
#endif
    /* 3. Runtime file /private/var/run/vayu_usb_serial written by init / M01 */
    FILE *fp = fopen("/private/var/run/vayu_usb_serial", "r");
    if (fp != NULL) {
        if (fgets(cand, (int)sizeof(cand), fp) != NULL) {
            size_t len = strlen(cand);
            while (len > 0U && (cand[len - 1U] == '\n' || cand[len - 1U] == '\r' || cand[len - 1U] == ' ')) {
                cand[--len] = '\0';
            }
            if (vayu_ld_is_valid_udid40(cand)) {
                snprintf(info->unique_device_id, sizeof(info->unique_device_id), "%s", cand);
                fclose(fp);
                return;
            }
        }
        fclose(fp);
    }
    /* 4. Environment override VAYU_USB_SERIAL */
    const char *env_ser = getenv("VAYU_USB_SERIAL");
    if (env_ser != NULL && vayu_ld_is_valid_udid40(env_ser)) {
        snprintf(info->unique_device_id, sizeof(info->unique_device_id), "%s", env_ser);
    }
}

static void
vayu_ensure_lockdown_dir(const char *lockdown_dir)
{
    if (lockdown_dir == NULL || lockdown_dir[0] == '\0') {
        return;
    }
    char sub[PATH_MAX];
    (void)mkdir(lockdown_dir, 0755);
    snprintf(sub, sizeof(sub), "%s/pair_records", lockdown_dir);
    (void)mkdir(sub, 0755);
    snprintf(sub, sizeof(sub), "%s/data_ark.plist", lockdown_dir);
    struct stat st;
    if (stat(sub, &st) != 0) {
        int fd = open(sub, O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (fd >= 0) {
            static const char empty_ark[] =
                "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
                "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                "<plist version=\"1.0\">\n<dict/>\n</plist>\n";
            ssize_t w = write(fd, empty_ark, sizeof(empty_ark) - 1U);
            (void)w;
            close(fd);
        }
    }
}

static void
vayu_detect_device_info(vayu_ld_device_info_t *info)
{
    vayu_ld_device_info_init(info, false);
#if defined(__APPLE__)
    char tmp[64];
    size_t sz = sizeof(tmp) - 1U;
    if (sysctlbyname("kern.osproductversion", tmp, &sz, NULL, 0) == 0 && sz > 0U) {
        tmp[sz < sizeof(tmp) ? sz : sizeof(tmp) - 1U] = '\0';
        bool is27 = (strncmp(tmp, "27", 2) == 0 || strncmp(tmp, "26", 2) == 0);
        vayu_ld_device_info_init(info, is27);
        snprintf(info->product_version, sizeof(info->product_version), "%s", tmp);
    }
    sz = sizeof(tmp) - 1U;
    if (sysctlbyname("kern.osversion", tmp, &sz, NULL, 0) == 0 && sz > 0U) {
        tmp[sz < sizeof(tmp) ? sz : sizeof(tmp) - 1U] = '\0';
        snprintf(info->build_version, sizeof(info->build_version), "%s", tmp);
    }
    sz = sizeof(tmp) - 1U;
    if (sysctlbyname("hw.machine", tmp, &sz, NULL, 0) == 0 && sz > 0U) {
        tmp[sz < sizeof(tmp) ? sz : sizeof(tmp) - 1U] = '\0';
        snprintf(info->product_type, sizeof(info->product_type), "%s", tmp);
    }
    sz = sizeof(tmp) - 1U;
    if (sysctlbyname("hw.model", tmp, &sz, NULL, 0) == 0 && sz > 0U) {
        tmp[sz < sizeof(tmp) ? sz : sizeof(tmp) - 1U] = '\0';
        snprintf(info->hardware_model, sizeof(info->hardware_model), "%s", tmp);
    }
#endif
}

static int
vayu_bridge_start(vayu_bridge_server_t *srv,
                  const vayu_lockdown_policy_t *pol,
                  const vayu_ld_device_info_t *info,
                  const char *media_root,
                  uint16_t ld_port,
                  uint16_t afc_port)
{
    memset(srv, 0, sizeof(*srv));
    srv->policy = *pol;
    srv->info = *info;
    srv->ld_listen_fd = -1;
    srv->afc_listen_fd = -1;
    atomic_init(&srv->stop, false);

    if (realpath(media_root, srv->root_real) == NULL) {
        return -1;
    }
    struct stat st;
    if (stat(srv->root_real, &st) != 0 || !S_ISDIR(st.st_mode)) {
        return -1;
    }

    srv->afc_listen_fd = vayu_bind_loopback(afc_port, &srv->afc_port);
    if (srv->afc_listen_fd < 0) {
        return -1;
    }

    srv->ld_listen_fd = vayu_bind_loopback(ld_port, &srv->ld_port);
    if (srv->ld_listen_fd < 0) {
        close(srv->afc_listen_fd);
        srv->afc_listen_fd = -1;
        return -1;
    }

    if (pthread_create(&srv->afc_accept_thr, NULL, vayu_afc_accept_loop, srv) != 0) {
        close(srv->ld_listen_fd);
        close(srv->afc_listen_fd);
        srv->ld_listen_fd = -1;
        srv->afc_listen_fd = -1;
        return -1;
    }
    srv->afc_thr_started = true;

    if (pthread_create(&srv->ld_accept_thr, NULL, vayu_ld_accept_loop, srv) != 0) {
        atomic_store(&srv->stop, true);
        shutdown(srv->afc_listen_fd, SHUT_RDWR);
        close(srv->afc_listen_fd);
        pthread_join(srv->afc_accept_thr, NULL);
        close(srv->ld_listen_fd);
        srv->ld_listen_fd = -1;
        srv->afc_listen_fd = -1;
        srv->afc_thr_started = false;
        return -1;
    }
    srv->ld_thr_started = true;
    return 0;
}

static void
vayu_bridge_stop(vayu_bridge_server_t *srv)
{
    atomic_store(&srv->stop, true);
    if (srv->ld_listen_fd >= 0) {
        shutdown(srv->ld_listen_fd, SHUT_RDWR);
        close(srv->ld_listen_fd);
        srv->ld_listen_fd = -1;
    }
    if (srv->afc_listen_fd >= 0) {
        shutdown(srv->afc_listen_fd, SHUT_RDWR);
        close(srv->afc_listen_fd);
        srv->afc_listen_fd = -1;
    }
    if (srv->ld_thr_started) {
        pthread_join(srv->ld_accept_thr, NULL);
        srv->ld_thr_started = false;
    }
    if (srv->afc_thr_started) {
        pthread_join(srv->afc_accept_thr, NULL);
        srv->afc_thr_started = false;
    }
}

#ifndef VAYU_LOCKDOWN_BRIDGE_NO_MAIN

static atomic_bool g_sig_stop = false;

static void
vayu_handle_signal(int sig)
{
    (void)sig;
    atomic_store(&g_sig_stop, true);
}

static void
vayu_read_bootargs(char *buf, size_t cap)
{
    if (buf == NULL || cap == 0U) {
        return;
    }
    buf[0] = '\0';
#if defined(__APPLE__)
    size_t len = cap - 1U;
    if (sysctlbyname("kern.bootargs", buf, &len, NULL, 0) == 0) {
        buf[len < cap ? len : cap - 1U] = '\0';
    }
#else
    const char *env = getenv("VAYU_BOOTARGS");
    if (env != NULL) {
        snprintf(buf, cap, "%s", env);
    }
#endif
}

int
main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, vayu_handle_signal);
    signal(SIGTERM, vayu_handle_signal);

    char bootargs[8192];
    vayu_read_bootargs(bootargs, sizeof(bootargs));

    const char *media_root = VAYU_LD_DEFAULT_MEDIA_ROOT;
    const char *cli_udid = NULL;
    int cli_ld_port = -1;
    int cli_afc_port = 0;
    bool cli_ios27 = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--bootargs") == 0 && i + 1 < argc) {
            snprintf(bootargs, sizeof(bootargs), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) {
            media_root = argv[++i];
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            cli_ld_port = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--afc-port") == 0 && i + 1 < argc) {
            cli_afc_port = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--udid") == 0 && i + 1 < argc) {
            cli_udid = argv[++i];
        } else if (strcmp(argv[i], "--ios27") == 0) {
            cli_ios27 = true;
        }
    }

    vayu_lockdown_policy_t pol = vayu_lockdown_parse_bootargs(bootargs);
    if (!pol.enabled) {
        fprintf(stderr, "vayu_lockdown_bridge: disabled (set vayu_lockdown_f39=1 to enable)\n");
        return 0;
    }

    /* Ensure /var/root/Library/Lockdown/{pair_records,data_ark.plist} writable if running as root */
    if (geteuid() == 0) {
        (void)mkdir("/private/var/root", 0755);
        (void)mkdir("/private/var/root/Library", 0755);
        vayu_ensure_lockdown_dir("/private/var/root/Library/Lockdown");
    }

    uint16_t ld_port = (cli_ld_port >= 0 && cli_ld_port <= 65535)
        ? (uint16_t)cli_ld_port : pol.lockdown_port;
    uint16_t afc_port = (cli_afc_port >= 0 && cli_afc_port <= 65535)
        ? (uint16_t)cli_afc_port : 0U;

    vayu_ld_device_info_t info;
    vayu_detect_device_info(&info);
    if (cli_ios27) {
        vayu_ld_device_info_init(&info, true);
    }
    vayu_load_usb_serial_udid(&info, bootargs);
    if (cli_udid != NULL && vayu_ld_is_valid_udid40(cli_udid)) {
        snprintf(info.unique_device_id, sizeof(info.unique_device_id), "%s", cli_udid);
    }

    /* Probe stock /usr/libexec/lockdownd first unless port 0 (ephemeral) or forced */
    if (ld_port != 0U && !pol.force_bridge) {
        vayu_stock_probe_res_t pr = vayu_probe_stock_lockdownd(ld_port);
        if (pr == VAYU_STOCK_HEALTHY_AFC) {
            fprintf(stderr,
                "vayu_lockdown_bridge: stock lockdownd on 127.0.0.1:%u already serves com.apple.afc; staying passive\n",
                (unsigned)ld_port);
            while (!atomic_load(&g_sig_stop)) {
                sleep(5);
            }
            return 0;
        }
        if (pr == VAYU_STOCK_NO_SEP_OR_ERR) {
            fprintf(stderr,
                "vayu_lockdown_bridge: stock lockdownd on 127.0.0.1:%u failed StartService(com.apple.afc) (missing SEP/pairing); waiting for port release or fallback\n",
                (unsigned)ld_port);
        }
    }

    vayu_bridge_server_t srv;
    if (vayu_bridge_start(&srv, &pol, &info, media_root, ld_port, afc_port) != 0) {
        fprintf(stderr, "vayu_lockdown_bridge: failed to bind lockdown=%u root=%s (errno=%d)\n",
                (unsigned)ld_port, media_root, errno);
        return 1;
    }

    fprintf(stdout,
        "vayu_lockdown_bridge: serving Apple Lockdown on 127.0.0.1:%u -> AFC (CFA6LPAA) on 127.0.0.1:%u root=%s ios=%s ssl=%s\n",
        (unsigned)srv.ld_port, (unsigned)srv.afc_port, srv.root_real,
        srv.info.product_version, srv.info.has_sep_tls ? "tls" : "plain-no-sep");
    fflush(stdout);

    while (!atomic_load(&g_sig_stop)) {
        struct timespec ts = { 0, 100000000L }; /* 100 ms */
        nanosleep(&ts, NULL);
    }

    vayu_bridge_stop(&srv);
    return 0;
}

#endif /* VAYU_LOCKDOWN_BRIDGE_NO_MAIN */
