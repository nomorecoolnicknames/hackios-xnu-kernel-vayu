/*
 * vayu_mac13_f42_10_logic.h — Pure C11 zero-float host-testable state machine
 * for F42-10: XNU getattrlistbulk(2) MNT_UNION traversal fix (`bsd/vfs/vfs_attrlist.c`),
 * proving exact root cause of live `mac13-f42` `clr=0 trav=0` (macOS 13.4 launchd ->
 * fts_read$INODE64 -> fts_build -> advance_directory -> getattrlistbulk) and verifying
 * refcount/iocount conservation, multi-layer stacks, zero-offset FS guard, snapshot
 * exclusion, concurrent-fd retry, auth-failure rollback, and cycle-hop limit.
 */

#ifndef VAYU_MAC13_F42_10_LOGIC_H
#define VAYU_MAC13_F42_10_LOGIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define F42_10_MAX_ENTRIES   32
#define F42_10_MAX_LAYERS    24
#define F42_10_MAX_HOPS      16

#define F42_10_MNT_UNION          0x00000020u
#define F42_10_FSOPT_SNAPSHOT     0x00000040u

typedef enum {
	F42_10_VDIR = 2,
	F42_10_VREG = 1
} f42_10_vtype_t;

typedef struct f42_10_vnode {
	int             id;
	f42_10_vtype_t  v_type;
	uint32_t        mnt_flag;
	bool            native_bulk;      /* true = APFS VNOP_GETATTRLISTBULK, false = bindfs -> ENOTSUP -> readdirattr */
	bool            zero_off_at_eof;  /* synthetic FS that leaves uio_offset == 0 at EOF */
	int             mac_err;          /* non-zero simulates mac_vnode_check_readdir failure */
	int             auth_err;         /* non-zero simulates vnode_authorize failure */
	int             ref_err;          /* non-zero simulates vnode_ref_ext failure */
	int             iocount;
	int             usecount;
	size_t          nentries;
	const char     *entries[F42_10_MAX_ENTRIES];
	struct f42_10_vnode *covered;     /* lower mount vnode returned by lookup_traverse_union */
} f42_10_vnode_t;

typedef struct {
	int64_t  fv_offset;
	bool     fv_buf_alloc;
	size_t   fv_bufsiz;
	size_t   fv_bufdone;
	size_t   fv_bufallocsiz;
	int64_t  fv_soff;
	int64_t  fv_eoff;
	int      fv_eofflag;
} f42_10_fvdata_t;

typedef struct {
	f42_10_vnode_t  *fg_data;
	int64_t          fg_offset;
	f42_10_fvdata_t  fvdata;
} f42_10_fd_t;

typedef struct {
	bool     union_fix_enabled;
	uint64_t clr_count;
	uint64_t trav_count;
	uint64_t bulk_trav_count;
	uint64_t retries_concurrent;
	uint64_t zero_off_guards;
} f42_10_vfs_stats_t;

static inline bool
f42_10_parse_boot_args(bool has_mac_f42, uint32_t mac_f42_val,
    bool has_union_fix, uint32_t union_fix_val)
{
	int en = 0;
	if (has_mac_f42 && mac_f42_val != 0) {
		en = 1;
	}
	if (has_union_fix) {
		en = (union_fix_val != 0) ? 1 : 0;
	}
	return en != 0;
}

static inline void
f42_10_fd_open(f42_10_fd_t *fd, f42_10_vnode_t *top)
{
	memset(fd, 0, sizeof(*fd));
	fd->fg_data = top;
	top->usecount++;
}

static inline void
f42_10_fd_close(f42_10_fd_t *fd)
{
	if (fd->fg_data != NULL) {
		fd->fg_data->usecount--;
		fd->fg_data = NULL;
	}
	fd->fvdata.fv_buf_alloc = false;
	fd->fvdata.fv_bufsiz = 0;
	fd->fvdata.fv_bufdone = 0;
	fd->fvdata.fv_bufallocsiz = 0;
}

/*
 * Models XNU getattrlistbulk(2) (`bsd/vfs/vfs_attrlist.c:4040-4274`) with and without
 * the F42-10 MNT_UNION traversal patch.
 *
 * `max_entries_per_call`: simulates userspace buffer capacity (>= 1).
 * `options`: supports F42_10_FSOPT_SNAPSHOT.
 * `snap_vp`: snapshot vnode used when F42_10_FSOPT_SNAPSHOT is set.
 * `inject_concurrent_switch`: if non-NULL, simulates another thread swapping fd->fg_data
 *   between fp_getfvp() and FV_LOCK(fvdata) on the first iteration.
 * Returns 0 on success (`*out_count` entries returned; 0 == EOF), or negative/errno > 0.
 */
static inline int
f42_10_getattrlistbulk(f42_10_fd_t *fd,
    const char **out_names,
    size_t max_entries_per_call,
    uint32_t options,
    f42_10_vnode_t *snap_vp,
    f42_10_vnode_t **inject_concurrent_switch,
    f42_10_vfs_stats_t *stats,
    int *out_count)
{
	int error = 0;
	int count = 0;
	int eofflag = 0;
	int union_hops = 0;
	f42_10_vnode_t *dvp = NULL;
	f42_10_fvdata_t *fv = &fd->fvdata;

	*out_count = 0;
	if (max_entries_per_call == 0) {
		return 34; /* ERANGE */
	}

get_from_fd:
	dvp = fd->fg_data;
	if (dvp == NULL) {
		return 9; /* EBADF */
	}
	/* vnode_getwithref(dvp) */
	dvp->iocount++;

	if ((options & F42_10_FSOPT_SNAPSHOT) != 0) {
		if (snap_vp == NULL) {
			dvp->iocount--;
			return 22; /* EINVAL */
		}
		dvp->iocount--;
		dvp = snap_vp;
		dvp->iocount++;
	}

	if (dvp->v_type != F42_10_VDIR) {
		dvp->iocount--;
		return 20; /* ENOTDIR */
	}
	if (dvp->mac_err != 0) {
		int err = dvp->mac_err;
		dvp->iocount--;
		return err;
	}
	if (dvp->auth_err != 0) {
		int err = dvp->auth_err;
		dvp->iocount--;
		return err;
	}

	/* Simulate concurrent thread switching fd->fg_data before FV_LOCK */
	if (inject_concurrent_switch != NULL && *inject_concurrent_switch != NULL) {
		f42_10_vnode_t *sw = *inject_concurrent_switch;
		*inject_concurrent_switch = NULL;
		sw->usecount++;
		fd->fg_data->usecount--;
		fd->fg_data = sw;
		fd->fg_offset = 0;
	}

	/* Under FV_LOCK(fvdata): verify fd->fg_data still matches dvp */
	if (stats->union_fix_enabled &&
	    (options & F42_10_FSOPT_SNAPSHOT) == 0 &&
	    fd->fg_data != dvp) {
		dvp->iocount--;
		stats->retries_concurrent++;
		goto get_from_fd;
	}

	if (fd->fg_offset == 0) {
		fv->fv_offset = 0;
		fv->fv_buf_alloc = false;
		fv->fv_bufsiz = 0;
		fv->fv_bufdone = 0;
		fv->fv_soff = 0;
		fv->fv_eoff = 0;
		fv->fv_eofflag = 0;
	}

unionread:
	error = 0;
	count = 0;
	eofflag = 0;

	/* Model both native VNOP_GETATTRLISTBULK (APFS) and readdirattr() fallback (bindfs) */
	if (dvp->native_bulk) {
		if (fv->fv_eofflag && !fv->fv_buf_alloc) {
			eofflag = 1;
			count = 0;
			error = 0;
		} else {
			size_t idx = (size_t)fv->fv_offset;
			while (idx < dvp->nentries && (size_t)count < max_entries_per_call) {
				out_names[count++] = dvp->entries[idx++];
			}
			if (idx >= dvp->nentries) {
				eofflag = 1;
				fv->fv_eofflag = 1;
				fv->fv_eoff = dvp->zero_off_at_eof ? 0 : (int64_t)idx;
			} else {
				fv->fv_eoff = (int64_t)idx;
			}
		}
	} else {
		/* bindfs -> VNOP_GETATTRLISTBULK returns ENOTSUP -> readdirattr() */
		if (fv->fv_eofflag && !fv->fv_buf_alloc) {
			eofflag = 1;
			count = 0;
			error = 0;
		} else {
			/* Refill internal dirbuf once if empty */
			if (fv->fv_bufsiz == 0) {
				if (fv->fv_eofflag) {
					fv->fv_buf_alloc = false;
					eofflag = 1;
					count = 0;
				} else {
					fv->fv_buf_alloc = true;
					fv->fv_bufallocsiz = 1024;
					fv->fv_soff = fv->fv_eoff;
					fv->fv_bufdone = (size_t)fv->fv_eoff;
					fv->fv_bufsiz = dvp->nentries;
					fv->fv_eoff = dvp->zero_off_at_eof ? 0 : (int64_t)dvp->nentries;
					fv->fv_eofflag = 1;
				}
			}
			if (!eofflag) {
				while (fv->fv_bufdone < fv->fv_bufsiz && (size_t)count < max_entries_per_call) {
					out_names[count++] = dvp->entries[fv->fv_bufdone++];
				}
				if (fv->fv_bufdone >= fv->fv_bufsiz) {
					fv->fv_bufdone = 0;
					fv->fv_bufsiz = 0;
					if ((size_t)count < max_entries_per_call) {
						/* Next loop iter in readdirattr() sees fv_eofflag and frees buf */
						fv->fv_buf_alloc = false;
						eofflag = 1;
					}
				}
			}
		}
	}

	/* F42-10 MNT_UNION traversal on EOF with count == 0 */
	if (stats->union_fix_enabled &&
	    error == 0 && count == 0 && eofflag != 0 &&
	    (options & F42_10_FSOPT_SNAPSHOT) == 0 &&
	    (dvp->mnt_flag & F42_10_MNT_UNION) != 0 &&
	    fd->fg_data == dvp &&
	    union_hops < F42_10_MAX_HOPS) {
		f42_10_vnode_t *uvp = dvp->covered;
		if (uvp != NULL) {
			/* lookup_traverse_union gives iocount on uvp */
			uvp->iocount++;
			int uerr = 0;
			if (uvp->v_type != F42_10_VDIR) {
				uerr = 20; /* ENOTDIR */
			}
			if (uerr == 0 && uvp->mac_err != 0) {
				uerr = uvp->mac_err;
			}
			if (uerr == 0 && uvp->auth_err != 0) {
				uerr = uvp->auth_err;
			}
			if (uerr == 0 && uvp->ref_err == 0) {
				uvp->usecount++;
				fd->fg_data = uvp;
				fd->fg_offset = 0;
				fv->fv_offset = 0;
				fv->fv_buf_alloc = false;
				fv->fv_bufsiz = 0;
				fv->fv_bufdone = 0;
				fv->fv_bufallocsiz = 0;
				fv->fv_soff = 0;
				fv->fv_eoff = 0;
				fv->fv_eofflag = 0;
				dvp->usecount--;
				dvp->iocount--;
				dvp = uvp;
				eofflag = 0;
				count = 0;
				union_hops++;
				stats->bulk_trav_count++;
				goto unionread;
			} else {
				uvp->iocount--;
			}
		}
	}

	if (count > 0) {
		fv->fv_offset = fv->fv_eoff;
		fd->fg_offset = fv->fv_offset;
		if (fd->fg_offset == 0 && fv->fv_eofflag != 0 &&
		    stats->union_fix_enabled &&
		    (dvp->mnt_flag & F42_10_MNT_UNION) != 0) {
			fd->fg_offset = 1;
			stats->zero_off_guards++;
		}
		*out_count = count;
		error = 0;
	} else if (error == 0 && !eofflag) {
		error = 34; /* ERANGE */
	}

	dvp->iocount--;
	return error;
}

static inline int
f42_10_format_status(char *buf, size_t bufsz,
    int union_en, uint64_t clr, uint64_t trav, uint64_t bulk,
    uint32_t gpu_done, uint32_t gpu_tot, uint64_t frames,
    int mux, uint32_t vid, int fifo)
{
	return snprintf(buf, bufsz,
	    "status: union_fix=%d clr=%llu trav=%llu bulk=%llu gpu=%u/%u frames=%llu mux=%d vid=%04x fifo=%d\n",
	    union_en, (unsigned long long)clr, (unsigned long long)trav, (unsigned long long)bulk,
	    gpu_done, gpu_tot, (unsigned long long)frames, mux, vid, fifo);
}

#endif /* VAYU_MAC13_F42_10_LOGIC_H */
