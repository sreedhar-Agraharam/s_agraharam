// SPDX-License-Identifier: LGPL-3.0-or-later
/*
 * Copyright © 2012 CohortFS, LLC.
 * Author: Adam C. Emerson <aemerson@linuxbox.com>
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public License
 * as published by the Free Software Foundation; either version 3 of
 * the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA
 * 02110-1301 USA
 *
 * -------------
 */

/**
 * @file   ds.c
 * @author Adam C. Emerson <aemerson@linuxbox.com>
 * @date   Mon Jul 30 12:29:22 2012
 *
 * @brief pNFS DS operations for Ceph
 *
 * This file implements the read, write, commit, and dispose
 * operations for Ceph data-server handles.
 *
 * Also, creating a data server handle -- now called via the DS itself.
 */

#ifdef CEPH_PNFS

#include "config.h"

#include <cephfs/libcephfs.h>
#include <fcntl.h>
#include "fsal_api.h"
#include "FSAL/fsal_commonlib.h"
#include "../fsal_private.h"
#include "fsal_up.h"
#include "internal.h"
#include "pnfs_utils.h"
#include "statx_compat.h"

#define min(a, b)                   \
	({                          \
		typeof(a) _a = (a); \
		typeof(b) _b = (b); \
		_a < _b ? _a : _b;  \
	})


/**
 * @brief Resolve Inode * from the DS wire host handle
 *
 * Layouts carry ceph_host_handle (not the obsolete wire_handle / vinodeno_t).
 * Block I/O APIs take Inode *, so each DS op looks the inode up and puts it.
 */
static int ds_lookup_inode(struct ceph_export *export, struct ds *ds,
			   struct Inode **in)
{
	inodeno_t ino;
	ino.val = ds->wire.hhdl.chk_ino;
	return ceph_ll_lookup_inode(export->cmount, ino, in);
}

/**
 * @brief Local invalidate
 *
 * A shortcut method for invalidating inode attributes.  It is
 * not sufficient to invalidate locally, but is immediate and
 * correct when the MDS and DS are colocated.
 */
static inline void local_invalidate(struct ds *ds, struct fsal_export *export)
{
	struct gsh_buffdesc key = { .addr = &ds->wire.hhdl,
				    .len = sizeof(ds->wire.hhdl) };
	/* Call through the up-vector; do not link up_async_invalidate
	 * (not exported to FSAL modules under --no-undefined). */
	(void)export->up_ops->invalidate(export->up_ops, &key,
					 FSAL_UP_INVALIDATE_ATTRS);
}

/**
 * @brief Release a DS handle
 *
 * @param[in] ds_pub The object to release
 */
static void ds_handle_release(struct fsal_ds_handle *const ds_pub)
{
	/* The private 'full' DS handle */
	struct ds *ds = container_of(ds_pub, struct ds, ds);

	gsh_free(ds, MEM_COMP_FSAL);
}

/**
 * @brief Read from a data-server handle.
 *
 * NFSv4.1 data server handles are disjount from normal
 * filehandles (in Ganesha, there is a ds_flag in the filehandle_v4_t
 * structure) and do not get loaded into mdcache or processed the
 * normal way.
 *
 * @param[in]  ds_pub           FSAL DS handle
 * @param[in]  stateid          The stateid supplied with the READ operation,
 *                              for validation
 * @param[in]  offset           The offset at which to read
 * @param[in]  requested_length Length of read requested (and size of buffer)
 * @param[out] buffer           The buffer to which to store read data
 * @param[out] supplied_length  Length of data read
 * @param[out] eof              True on end of file
 *
 * @return An NFSv4.1 status code.
 */
static nfsstat4 ds_read(struct fsal_ds_handle *const ds_pub,
			const stateid4 *stateid, const offset4 offset,
			const count4 requested_length, void *const buffer,
			count4 *const supplied_length, bool *const end_of_file)
{
	/* The private 'full' export */
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);
	/* The private 'full' DS handle */
	struct ds *ds = container_of(ds_pub, struct ds, ds);
	/* The OSD number for this machine */
	int local_OSD = 0;
	/* Inode resolved from the layout's host handle */
	struct Inode *in = NULL;
	/* Width of a stripe in the file */
	uint32_t stripe_width = 0;
	/* Beginning of a block */
	uint64_t block_start = 0;
	/* Number of the stripe being read */
	uint32_t stripe = 0;
	/* Internal offset within the stripe */
	uint32_t internal_offset = 0;
	/* The amount actually read */
	int amount_read = 0;
	/* Stripe→OSD check / lookup status */
	int rc = 0;

	/* Find out what my OSD ID is, so we can avoid talking to
	   other OSDs. */

	local_OSD = ceph_get_local_osd(export->cmount);
	if (local_OSD < 0)
		return posix2nfs4_error(-local_OSD);

	rc = ds_lookup_inode(export, ds, &in);
	if (rc < 0)
		return posix2nfs4_error(-rc);

	/* Find out what stripe we're writing to and where within the
	   stripe. */

	stripe_width = ds->wire.layout.fl_stripe_unit;
	stripe = offset / stripe_width;
	block_start = stripe * stripe_width;
	internal_offset = offset - block_start;

	rc = ceph_ll_get_stripe_osd(export->cmount, in, stripe,
				    &(ds->wire.layout));

	if (rc < 0) {
		ceph_ll_put(export->cmount, in);
		return posix2nfs4_error(-rc);
	}

	if (local_OSD != rc) {
		ceph_ll_put(export->cmount, in);
		return NFS4ERR_PNFS_IO_HOLE;
	}

	amount_read = ceph_ll_read_block(export->cmount, in,
					 stripe, buffer, internal_offset,
					 min((stripe_width - internal_offset),
					     requested_length),
					 &(ds->wire.layout));
	ceph_ll_put(export->cmount, in);
	if (amount_read < 0)
		return posix2nfs4_error(-amount_read);

	*supplied_length = amount_read;

	*end_of_file = false;

	return NFS4_OK;
}

/**
 *
 * @brief Write to a data-server handle.
 *
 * This performs a DS write not going through the data server unless
 * FILE_SYNC4 is specified, in which case it opens via Inode *
 * and performs an MDS write so size/mtime are updated
 *
 * @param[in]  ds_pub           FSAL DS handle
 * @param[in]  stateid          The stateid supplied with the READ operation,
 *                              for validation
 * @param[in]  offset           The offset at which to read
 * @param[in]  write_length     Length of write requested (and size of buffer)
 * @param[out] buffer           The buffer to which to store read data
 * @param[in]  stability wanted Stability of write
 * @param[out] written_length   Length of data written
 * @param[out] writeverf        Write verifier
 * @param[out] stability_got    Stability used for write (must be as
 *                              or more stable than request)
 *
 * @return An NFSv4.1 status code.
 */
static nfsstat4 ds_write(struct fsal_ds_handle *const ds_pub,
			 const stateid4 *stateid, const offset4 offset,
			 const count4 write_length, const void *buffer,
			 const stable_how4 stability_wanted,
			 count4 *const written_length,
			 verifier4 *const writeverf,
			 stable_how4 *const stability_got)
{
	/* The private 'full' export */
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);
	/* The private 'full' DS handle */
	struct ds *ds = container_of(ds_pub, struct ds, ds);
	/* Inode resolved from the layout's host handle */
	struct Inode *in = NULL;
	/* The OSD number for this host */
	int local_OSD = 0;
	/* Width of a stripe in the file */
	uint32_t stripe_width = 0;
	/* Beginning of a block */
	uint64_t block_start = 0;
	/* Number of the stripe being written */
	uint32_t stripe = 0;
	/* Internal offset within the stripe */
	uint32_t internal_offset = 0;
	/* The amount actually written */
	int32_t amount_written = 0;
	/* The adjusted write length, confined to one object */
	uint32_t adjusted_write = 0;
	/* Return code from ceph calls either success/failure and osd number*/
	int ceph_status = 0;

	memset(*writeverf, 0, NFS4_VERIFIER_SIZE);

	/* Find out what my OSD ID is, so we can avoid talking to
	   other OSDs. */

	local_OSD = ceph_get_local_osd(export->cmount);
	if (local_OSD < 0)
		return posix2nfs4_error(-local_OSD);

	ceph_status = ds_lookup_inode(export, ds, &in);
	if (ceph_status < 0)
		return posix2nfs4_error(-ceph_status);

	/* Find out what stripe we're writing to and where within the
	   stripe. */

	stripe_width = ds->wire.layout.fl_stripe_unit;
	stripe = offset / stripe_width;
	block_start = stripe * stripe_width;
	internal_offset = offset - block_start;

	ceph_status = ceph_ll_get_stripe_osd(export->cmount, in, stripe,
					     &(ds->wire.layout));
	if (ceph_status < 0) {
		ceph_ll_put(export->cmount, in);
		return posix2nfs4_error(-ceph_status);
	}

	if (local_OSD != ceph_status) {
		ceph_ll_put(export->cmount, in);
		return NFS4ERR_PNFS_IO_HOLE;
	}

	adjusted_write = min((stripe_width - internal_offset), write_length);

	/* If the client specifies FILE_SYNC4, open via Inode 8 and use
	   the MDS path so size and mtime are updated( ceph_ll_connectable_m is gone
	   lookup+open replaces that old "connect the FH" step" */
	if (stability_wanted == FILE_SYNC4) {
		Fh *descriptor = NULL;

		ceph_status = fsal_ceph_ll_open(export->cmount,
						in, O_WRONLY,
						&descriptor, &op_ctx->creds);
		if (ceph_status != 0) {
			LogMajor(COMPONENT_FSAL, "Open failed with: %d",
				 ceph_status);
			ceph_ll_put(export->cmount, in);
			return posix2nfs4_error(-ceph_status);
		}

		amount_written = ceph_ll_write(export->cmount, descriptor,
					       offset, adjusted_write, buffer);

		if (amount_written < 0) {
			LogMajor(COMPONENT_FSAL, "Write failed with: %d",
				 amount_written);
			ceph_ll_close(export->cmount, descriptor);
			ceph_ll_put(export->cmount, in);
			return posix2nfs4_error(-amount_written);
		}

		ceph_status = ceph_ll_fsync(export->cmount, descriptor, 0);
		if (ceph_status < 0) {
			LogMajor(COMPONENT_FSAL, "fsync failed with: %d",
				 ceph_status);
			ceph_ll_close(export->cmount, descriptor);
			ceph_ll_put(export->cmount, in);
			return posix2nfs4_error(-ceph_status);
		}

		ceph_status = ceph_ll_close(export->cmount, descriptor);
		if (ceph_status < 0) {
			LogMajor(COMPONENT_FSAL, "close failed with: %d",
				 ceph_status);
			ceph_ll_put(export->cmount, in);
			return posix2nfs4_error(-ceph_status);
		}

		/* invalidate client caches */
		local_invalidate(ds, &export->export);

		*written_length = amount_written;
		*stability_got = FILE_SYNC4;
	} else {
		/* FILE_SYNC4 wasn't specified, so we don't have to
		   bother with the MDS. */

		amount_written = ceph_ll_write_block(
			export->cmount, in, stripe,
			(char *)buffer, internal_offset, adjusted_write,
			&(ds->wire.layout), ds->wire.snapseq,
			(stability_wanted == DATA_SYNC4));
		if (amount_written < 0)
		{
			ceph_ll_put(export->cmount, in);
			return posix2nfs4_error(-amount_written);
		}

		*written_length = amount_written;
		*stability_got = stability_wanted;
	}

	ceph_ll_put(export->cmount, in);
	return NFS4_OK;
}

/**
 * @brief Commit a byte range to a DS handle.
 *
 * NFSv4.1 data server filehandles are disjount from normal
 * filehandles (in Ganesha, there is a ds_flag in the filehandle_v4_t
 * structure) and do not get loaded into mdcache or processed the
 * normal way.
 *
 * Experimental files-layout path: prefer LAYOUTCOMMIT on the MDS.
 * Optional COMMIT_FIX path still flushes OSD buffers via
 * ceph_ll_commit_blocks when enabled at compile time.
 *
 * @param[in]  ds_pub    FSAL DS handle
 * @param[in]  offset    Start of commit window
 * @param[in]  count     Length of commit window
 * @param[out] writeverf Write verifier
 *
 * @return An NFSv4.1 status code.
 */
static nfsstat4 ds_commit(struct fsal_ds_handle *const ds_pub,
			  const offset4 offset, const count4 count,
			  verifier4 *const writeverf)
{
#ifdef COMMIT_FIX
	/* The private 'full' export */
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);
	/* The private 'full' DS handle */
	struct ds *ds = container_of(ds_pub, struct ds, ds);
	struct Inode *in = NULL;
	/* Error return from Ceph */
	int rc = 0;

	rc = ds_lookup_inode(export, ds, &in);
	if (rc < 0)
		return posix2nfs4_error(-rc);

	rc = ceph_ll_commit_blocks(export->cmount, in, offset,
				   (count == 0) ? UINT64_MAX : count);
	ceph_ll_put(export->cmount, in);
	if (rc < 0)
		return posix2nfs4_error(-rc);

#endif /* COMMIT_FIX */

	memset(*writeverf, 0, NFS4_VERIFIER_SIZE);

	LogCrit(COMPONENT_PNFS, "Commits should go to MDS\n");
	return NFS4_OK;
}

/**
 * @brief Try to create a FSAL data server handle from a wire handle
 *
 * This function creates a FSAL data server handle from a client
 * supplied "wire" handle.  This is also where validation gets done,
 * since PUTFH is the only operation that can return
 * NFS4ERR_BADHANDLE.
 *
 * @param[in]  pds      FSAL pNFS DS
 * @param[in]  desc     Buffer from which to create the file
 * @param[out] handle   FSAL DS handle
 *
 * @return NFSv4.1 error codes.
 */

static nfsstat4 make_ds_handle(struct fsal_pnfs_ds *const pds,
			       const struct gsh_buffdesc *const desc,
			       struct fsal_ds_handle **const handle, int flags)
{
	struct ds_wire *dsw = (struct ds_wire *)desc->addr;
	struct ds *ds; /* Handle to be created */

	*handle = NULL;

	if (desc->len != sizeof(struct ds_wire))
		return NFS4ERR_BADHANDLE;

	if (dsw->layout.fl_stripe_unit == 0)
		return NFS4ERR_BADHANDLE;

	ds = gsh_calloc(1, sizeof(struct ds), MEM_COMP_FSAL);

	*handle = &ds->ds;

	memcpy(&ds->wire, desc->addr, desc->len);
	return NFS4_OK;
}

void pnfs_ds_ops_init(struct fsal_pnfs_ds_ops *ops)
{
	memcpy(ops, &def_pnfs_ds_ops, sizeof(struct fsal_pnfs_ds_ops));
	ops->make_ds_handle = make_ds_handle;
	ops->dsh_release = ds_handle_release;
	ops->dsh_read = ds_read;
	ops->dsh_write = ds_write;
	ops->dsh_commit = ds_commit;
}

#endif /* CEPH_PNFS */
