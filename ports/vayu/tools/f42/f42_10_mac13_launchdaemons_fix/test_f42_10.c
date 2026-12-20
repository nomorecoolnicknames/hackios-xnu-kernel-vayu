/*
 * test_f42_10.c — C11 ASan+UBSan host unit tests for F42-10 (`getattrlistbulk(2)`
 * `MNT_UNION` traversal fix for macOS 13.4 `/sbin/launchd` `fts_read$INODE64`).
 *
 * Build & run:
 *   gcc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -O2 -g \
 *       test_f42_10.c -o test_f42_10 && ./test_f42_10
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vayu_mac13_f42_10_logic.h"

static int g_checks = 0;
static int g_fails = 0;

#define CHECK(cond, fmt, ...)                                                        \
	do {                                                                             \
		g_checks++;                                                                  \
		if (!(cond)) {                                                               \
			g_fails++;                                                               \
			fprintf(stderr, "FAIL [%s:%d]: " fmt "\n", __func__, __LINE__,           \
			    ##__VA_ARGS__);                                                      \
		}                                                                            \
	} while (0)

static bool
contains_name(const char *const *list, size_t n, const char *target)
{
	for (size_t i = 0; i < n; i++) {
		if (list[i] != NULL && strcmp(list[i], target) == 0) {
			return true;
		}
	}
	return false;
}

static size_t
drain_dir(f42_10_fd_t *fd, const char **collected, size_t cap,
    size_t batch_size, uint32_t options, f42_10_vnode_t *snap_vp,
    f42_10_vnode_t **inject_sw, f42_10_vfs_stats_t *stats, int *last_err)
{
	size_t total = 0;
	int guard = 0;
	*last_err = 0;
	while (guard++ < 128) {
		const char *batch[F42_10_MAX_ENTRIES];
		int cnt = 0;
		int err = f42_10_getattrlistbulk(fd, batch, batch_size, options,
		    snap_vp, inject_sw, stats, &cnt);
		if (err != 0) {
			*last_err = err;
			break;
		}
		if (cnt == 0) {
			break;
		}
		for (int i = 0; i < cnt && total < cap; i++) {
			collected[total++] = batch[i];
		}
	}
	CHECK(guard < 128, "drain_dir hit loop guard (infinite loop!)");
	return total;
}

static void
test_boot_arg_gating(void)
{
	CHECK(!f42_10_parse_boot_args(false, 0, false, 0), "default must be OFF (0)");
	CHECK(f42_10_parse_boot_args(true, 1, false, 0), "vayu_mac_f42=1 arms fix");
	CHECK(!f42_10_parse_boot_args(true, 1, true, 0), "explicit vayu_union_eof_fix=0 overrides");
	CHECK(f42_10_parse_boot_args(false, 0, true, 1), "explicit vayu_union_eof_fix=1 arms fix");
}

/*
 * Exact reproduction of live `mac13-f42` RAM-probe:
 *   Top bindfs (MNT_UNION): com.apple.bluetoothd.plist
 *   Lower bindfs (aqua-final): WindowServer, cfprefsd, loginwindow, launchservicesd, powerd, coreservicesd
 */
static void
test_live_mac13_repro_and_fix(void)
{
	const char *aqua_daemons[] = {
		"com.apple.WindowServer.plist",
		"com.apple.cfprefsd.xpc.daemon.plist",
		"com.apple.loginwindow.plist",
		"com.apple.coreservices.launchservicesd.plist",
		"com.apple.powerd.plist",
		"com.apple.coreservicesd.plist",
	};

	/* 1. Default OFF (stock XNU getattrlistbulk): reproduces live mac13-f42 bug! */
	{
		f42_10_vnode_t lower = {
			.id = 1, .v_type = F42_10_VDIR, .mnt_flag = 0, .native_bulk = false,
			.nentries = 6,
		};
		for (size_t i = 0; i < 6; i++) lower.entries[i] = aqua_daemons[i];

		f42_10_vnode_t upper = {
			.id = 2, .v_type = F42_10_VDIR, .mnt_flag = F42_10_MNT_UNION, .native_bulk = false,
			.nentries = 1, .entries = { "com.apple.bluetoothd.plist" },
			.covered = &lower,
		};

		f42_10_fd_t fd;
		f42_10_vfs_stats_t st = { .union_fix_enabled = false };
		const char *seen[32];
		int err = 0;

		f42_10_fd_open(&fd, &upper);
		size_t n = drain_dir(&fd, seen, 32, 8, 0, NULL, NULL, &st, &err);
		f42_10_fd_close(&fd);

		CHECK(err == 0, "default OFF no error");
		CHECK(n == 1, "stock XNU sees ONLY bluetoothd (got %zu)", n);
		CHECK(contains_name(seen, n, "com.apple.bluetoothd.plist"), "bluetoothd visible");
		CHECK(!contains_name(seen, n, "com.apple.WindowServer.plist"), "WindowServer hidden");
		CHECK(!contains_name(seen, n, "com.apple.cfprefsd.xpc.daemon.plist"), "cfprefsd hidden");
		CHECK(st.bulk_trav_count == 0, "bulk_trav == 0 when OFF");
		CHECK(upper.iocount == 0 && upper.usecount == 0, "upper refcounts clean");
		CHECK(lower.iocount == 0 && lower.usecount == 0, "lower refcounts clean");
	}

	/* 2. F42-10 ON across EVERY batch size 1..16 AND both bindfs (readdirattr) and APFS (native) */
	for (int native = 0; native <= 1; native++) {
		for (size_t bs = 1; bs <= 16; bs++) {
			f42_10_vnode_t lower = {
				.id = 1, .v_type = F42_10_VDIR, .mnt_flag = 0, .native_bulk = (native != 0),
				.nentries = 6,
			};
			for (size_t i = 0; i < 6; i++) lower.entries[i] = aqua_daemons[i];

			f42_10_vnode_t upper = {
				.id = 2, .v_type = F42_10_VDIR, .mnt_flag = F42_10_MNT_UNION, .native_bulk = (native != 0),
				.nentries = 1, .entries = { "com.apple.bluetoothd.plist" },
				.covered = &lower,
			};

			f42_10_fd_t fd;
			f42_10_vfs_stats_t st = { .union_fix_enabled = true };
			const char *seen[32];
			int err = 0;

			f42_10_fd_open(&fd, &upper);
			size_t n = drain_dir(&fd, seen, 32, bs, 0, NULL, NULL, &st, &err);
			f42_10_fd_close(&fd);

			CHECK(err == 0, "native=%d bs=%zu err=%d", native, bs, err);
			CHECK(n == 7, "native=%d bs=%zu expected 7 daemons, got %zu", native, bs, n);
			CHECK(contains_name(seen, n, "com.apple.bluetoothd.plist"), "bluetoothd seen");
			CHECK(contains_name(seen, n, "com.apple.WindowServer.plist"), "WindowServer seen");
			CHECK(contains_name(seen, n, "com.apple.cfprefsd.xpc.daemon.plist"), "cfprefsd seen");
			CHECK(contains_name(seen, n, "com.apple.loginwindow.plist"), "loginwindow seen");
			CHECK(contains_name(seen, n, "com.apple.coreservices.launchservicesd.plist"), "launchservicesd seen");
			CHECK(contains_name(seen, n, "com.apple.powerd.plist"), "powerd seen");
			CHECK(st.bulk_trav_count == 1, "native=%d bs=%zu bulk_trav=%llu",
			    native, bs, (unsigned long long)st.bulk_trav_count);
			CHECK(upper.iocount == 0 && upper.usecount == 0, "upper refcounts balanced");
			CHECK(lower.iocount == 0 && lower.usecount == 0, "lower refcounts balanced");
		}
	}
}

/*
 * 4-layer stack: empty layer -> wifi -> cam -> aqua-final (mixed native + bindfs)
 */
static void
test_stacked_4layer_and_empty_upper(void)
{
	f42_10_vnode_t l3 = {
		.id = 3, .v_type = F42_10_VDIR, .mnt_flag = 0, .native_bulk = false,
		.nentries = 2, .entries = { "com.apple.WindowServer.plist", "com.apple.Dock.agent.plist" },
	};
	f42_10_vnode_t l2 = {
		.id = 2, .v_type = F42_10_VDIR, .mnt_flag = F42_10_MNT_UNION, .native_bulk = true,
		.nentries = 1, .entries = { "com.hakios.vayucamd.plist" },
		.covered = &l3,
	};
	f42_10_vnode_t l1 = {
		.id = 1, .v_type = F42_10_VDIR, .mnt_flag = F42_10_MNT_UNION, .native_bulk = false,
		.nentries = 1, .entries = { "com.apple.airportd.plist" },
		.covered = &l2,
	};
	f42_10_vnode_t l0 = {
		.id = 0, .v_type = F42_10_VDIR, .mnt_flag = F42_10_MNT_UNION, .native_bulk = false,
		.nentries = 0, /* completely empty top mount */
		.covered = &l1,
	};

	f42_10_fd_t fd;
	f42_10_vfs_stats_t st = { .union_fix_enabled = true };
	const char *seen[32];
	int err = 0;

	f42_10_fd_open(&fd, &l0);
	size_t n = drain_dir(&fd, seen, 32, 2, 0, NULL, NULL, &st, &err);
	f42_10_fd_close(&fd);

	CHECK(err == 0, "4-layer stack err=0");
	CHECK(n == 4, "4-layer stack saw all 4 entries (got %zu)", n);
	CHECK(st.bulk_trav_count == 3, "3 union hops across 4 layers (got %llu)",
	    (unsigned long long)st.bulk_trav_count);
	CHECK(contains_name(seen, n, "com.apple.airportd.plist"), "wifi seen");
	CHECK(contains_name(seen, n, "com.hakios.vayucamd.plist"), "cam seen");
	CHECK(contains_name(seen, n, "com.apple.WindowServer.plist"), "WindowServer seen");
	CHECK(contains_name(seen, n, "com.apple.Dock.agent.plist"), "Dock seen");
	CHECK(l0.iocount == 0 && l0.usecount == 0, "l0 refs 0");
	CHECK(l1.iocount == 0 && l1.usecount == 0, "l1 refs 0");
	CHECK(l2.iocount == 0 && l2.usecount == 0, "l2 refs 0");
	CHECK(l3.iocount == 0 && l3.usecount == 0, "l3 refs 0");
}

/*
 * Edge cases:
 *  - Zero-offset FS at EOF (guard prevents !fg_offset infinite loop)
 *  - FSOPT_LIST_SNAPSHOT excluded from union traversal
 *  - Concurrent fd swap retry under FV_LOCK
 *  - Lower layer auth/MAC/non-dir/ref failure leaves fp intact and leaks 0 refs
 *  - Pathological cycle stops cleanly at F42_10_MAX_HOPS (16)
 */
static void
test_edge_cases_and_safety_guards(void)
{
	/* 1. Zero-offset FS guard */
	{
		f42_10_vnode_t lower = {
			.id = 10, .v_type = F42_10_VDIR, .mnt_flag = 0, .native_bulk = false,
			.nentries = 1, .entries = { "lower.plist" },
		};
		f42_10_vnode_t upper = {
			.id = 11, .v_type = F42_10_VDIR, .mnt_flag = F42_10_MNT_UNION,
			.native_bulk = false, .zero_off_at_eof = true,
			.nentries = 1, .entries = { "upper.plist" },
			.covered = &lower,
		};
		f42_10_fd_t fd;
		f42_10_vfs_stats_t st = { .union_fix_enabled = true };
		const char *seen[16];
		int err = 0;

		f42_10_fd_open(&fd, &upper);
		size_t n = drain_dir(&fd, seen, 16, 4, 0, NULL, NULL, &st, &err);
		f42_10_fd_close(&fd);

		CHECK(err == 0 && n == 2, "zero-offset FS drained both entries (n=%zu err=%d)", n, err);
		CHECK(st.zero_off_guards == 1, "zero-offset guard fired once");
		CHECK(st.bulk_trav_count == 1, "traversed after zero-offset guard");
		CHECK(upper.iocount == 0 && upper.usecount == 0, "upper refs 0");
		CHECK(lower.iocount == 0 && lower.usecount == 0, "lower refs 0");
	}

	/* 2. FSOPT_LIST_SNAPSHOT does NOT traverse union */
	{
		f42_10_vnode_t lower = {
			.id = 20, .v_type = F42_10_VDIR, .mnt_flag = 0, .native_bulk = true,
			.nentries = 1, .entries = { "lower.plist" },
		};
		f42_10_vnode_t snap = {
			.id = 21, .v_type = F42_10_VDIR, .mnt_flag = F42_10_MNT_UNION, .native_bulk = true,
			.nentries = 1, .entries = { "snap.plist" },
			.covered = &lower,
		};
		f42_10_vnode_t top = {
			.id = 22, .v_type = F42_10_VDIR, .mnt_flag = F42_10_MNT_UNION, .native_bulk = true,
			.nentries = 1, .entries = { "top.plist" },
			.covered = &lower,
		};
		f42_10_fd_t fd;
		f42_10_vfs_stats_t st = { .union_fix_enabled = true };
		const char *seen[16];
		int err = 0;

		f42_10_fd_open(&fd, &top);
		size_t n = drain_dir(&fd, seen, 16, 4, F42_10_FSOPT_SNAPSHOT, &snap, NULL, &st, &err);
		f42_10_fd_close(&fd);

		CHECK(err == 0 && n == 1 && strcmp(seen[0], "snap.plist") == 0,
		    "snapshot only enumerates snap");
		CHECK(st.bulk_trav_count == 0, "snapshot never traverses union");
		CHECK(top.iocount == 0 && top.usecount == 0, "top refs 0");
		CHECK(snap.iocount == 0 && snap.usecount == 0, "snap refs 0");
		CHECK(lower.iocount == 0 && lower.usecount == 0, "lower refs 0");
	}

	/* 3. Concurrent thread swaps fd->fg_data before FV_LOCK */
	{
		f42_10_vnode_t lower = {
			.id = 30, .v_type = F42_10_VDIR, .mnt_flag = 0, .native_bulk = false,
			.nentries = 2, .entries = { "a.plist", "b.plist" },
		};
		f42_10_vnode_t upper = {
			.id = 31, .v_type = F42_10_VDIR, .mnt_flag = F42_10_MNT_UNION, .native_bulk = false,
			.nentries = 1, .entries = { "top.plist" },
			.covered = &lower,
		};
		f42_10_fd_t fd;
		f42_10_vfs_stats_t st = { .union_fix_enabled = true };
		f42_10_vnode_t *inject = &lower;
		const char *seen[16];
		int err = 0;

		f42_10_fd_open(&fd, &upper);
		size_t n = drain_dir(&fd, seen, 16, 4, 0, NULL, &inject, &st, &err);
		f42_10_fd_close(&fd);

		CHECK(err == 0 && n == 2, "concurrent swap cleanly retried on lower (n=%zu)", n);
		CHECK(st.retries_concurrent == 1, "concurrent retry counted");
		CHECK(upper.iocount == 0 && upper.usecount == 0, "upper refs 0");
		CHECK(lower.iocount == 0 && lower.usecount == 0, "lower refs 0");
	}

	/* 4. Auth / MAC / non-VDIR / ref_err rollback on lower layer */
	for (int mode = 0; mode < 4; mode++) {
		f42_10_vnode_t lower = {
			.id = 40 + mode,
			.v_type = (mode == 0) ? F42_10_VREG : F42_10_VDIR,
			.mac_err = (mode == 1) ? 1 : 0,
			.auth_err = (mode == 2) ? 13 : 0,
			.ref_err = (mode == 3) ? 2 : 0,
			.nentries = 1, .entries = { "secret.plist" },
		};
		f42_10_vnode_t upper = {
			.id = 49, .v_type = F42_10_VDIR, .mnt_flag = F42_10_MNT_UNION, .native_bulk = false,
			.nentries = 1, .entries = { "ok.plist" },
			.covered = &lower,
		};
		f42_10_fd_t fd;
		f42_10_vfs_stats_t st = { .union_fix_enabled = true };
		const char *seen[16];
		int err = 0;

		f42_10_fd_open(&fd, &upper);
		size_t n = drain_dir(&fd, seen, 16, 4, 0, NULL, NULL, &st, &err);
		CHECK(fd.fg_data == &upper, "mode=%d failed lower left fd on upper", mode);
		f42_10_fd_close(&fd);

		CHECK(err == 0 && n == 1, "mode=%d returned only upper entry cleanly", mode);
		CHECK(st.bulk_trav_count == 0, "mode=%d no bulk traverse recorded", mode);
		CHECK(upper.iocount == 0 && upper.usecount == 0, "mode=%d upper refs 0", mode);
		CHECK(lower.iocount == 0 && lower.usecount == 0, "mode=%d lower refs 0", mode);
	}

	/* 5. Pathological empty cycle stops at F42_10_MAX_HOPS (16) */
	{
		f42_10_vnode_t cycA = { .id = 50, .v_type = F42_10_VDIR, .mnt_flag = F42_10_MNT_UNION, .nentries = 0 };
		f42_10_vnode_t cycB = { .id = 51, .v_type = F42_10_VDIR, .mnt_flag = F42_10_MNT_UNION, .nentries = 0 };
		cycA.covered = &cycB;
		cycB.covered = &cycA;

		f42_10_fd_t fd;
		f42_10_vfs_stats_t st = { .union_fix_enabled = true };
		const char *out[4];
		int cnt = -1;

		f42_10_fd_open(&fd, &cycA);
		int err = f42_10_getattrlistbulk(&fd, out, 4, 0, NULL, NULL, &st, &cnt);
		f42_10_fd_close(&fd);

		CHECK(err == 0 && cnt == 0, "cycle terminated cleanly with EOF");
		CHECK(st.bulk_trav_count == F42_10_MAX_HOPS, "cycle capped at %d hops (got %llu)",
		    F42_10_MAX_HOPS, (unsigned long long)st.bulk_trav_count);
		CHECK(cycA.iocount == 0 && cycA.usecount == 0, "cycA refs 0");
		CHECK(cycB.iocount == 0 && cycB.usecount == 0, "cycB refs 0");
	}
}

static void
test_status_format(void)
{
	char buf[256];
	int n = f42_10_format_status(buf, sizeof(buf), 1, 0, 0, 4, 12, 12, 60, 1, 0x05ac, 1);
	CHECK(n > 0 && (size_t)n < sizeof(buf), "status fits in 256B");
	CHECK(strcmp(buf,
	    "status: union_fix=1 clr=0 trav=0 bulk=4 gpu=12/12 frames=60 mux=1 vid=05ac fifo=1\n") == 0,
	    "unexpected status line: %s", buf);
}

int
main(void)
{
	test_boot_arg_gating();
	test_live_mac13_repro_and_fix();
	test_stacked_4layer_and_empty_upper();
	test_edge_cases_and_safety_guards();
	test_status_format();

	printf("[F42-10] %d checks, %d failures\n", g_checks, g_fails);
	return (g_fails == 0) ? 0 : 1;
}
