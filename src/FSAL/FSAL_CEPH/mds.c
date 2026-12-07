// SPDX-License-Identifier: LGPL-3.0-or-later
/*
 * Copyright © 2012-2014, CohortFS, LLC.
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

#include "ip_utils.h"
#include <cephfs/libcephfs.h>
#include "fsal.h"
#include "fsal_types.h"
#include "fsal_api.h"
#include "fsal_up.h"
#include "pnfs_utils.h"
#include "internal.h"
#include "nfs_exports.h"
#include "FSAL/fsal_commonlib.h"
#include "statx_compat.h"

#ifdef CEPH_PNFS

/**
 * Linux supports a stripe pattern with no more than 4096 stripes, but
 * for now we stick to 1024 to keep them da_addrs from being too
 * gigantic.
 */

static const size_t BIGGEST_PATTERN = 1024;

/**
 * @file   FSAL_CEPH/mds.c
 * @author Adam C. Emerson <aemerson@linuxbox.com>
 * @date Wed Oct 22 13:24:33 2014
 *
 * @brief pNFS Metadata Server Operations for the Ceph FSAL
 *
 * This file implements the layoutget, layoutreturn, layoutcommit,
 * getdeviceinfo, and getdevicelist operations and export query
 * support for the Ceph FSAL.
 *
 * Note: layout fencing via ceph_ll_hold_rw / initiate_recall was removed;
 * those Ceph APIs no longer exist. Experimental path has no strong recall.
 *
 * Deviceid layout (host order, opaque on the wire):
 *   fsal_id     = FSAL_ID_CEPH
 *   device_id4  = gsh export_id (needed because GETDEVICEINFO has no PUTFH)
 *   devid       = Ceph inode number
 */

/**
 * @brief Walk stacked fsal_export to the CEPH export.
 *
 * gsh_export->fsal_export is typically MDCACHE (top of stack). LAYOUTGET
 * reaches CEPH via mdcache subcall (which switches op_ctx->fsal_export).
 * GETDEVICEINFO has no FH/subcall, so we must walk sub_export ourselves —
 * same pattern as ceph_deleg_cb() in handle.c.
 */
static struct ceph_export *
ceph_export_from_fsal_export(struct fsal_export *scan)
{
	while (scan != NULL && scan->fsal != &CephFSM.fsal)
		scan = scan->sub_export;
	if (scan == NULL)
		return NULL;
	return container_of(scan, struct ceph_export, export);
}

/**
 * @brief Resolve ceph_export for a pNFS deviceid.
 *
 * GETDEVICEINFO is typically SEQUENCE+GETDEVICEINFO with no current FH, so
 * op_ctx->fsal_export may be NULL. LAYOUTGET stores export_id in
 * deviceid.device_id4; look that up and use it directly.
 *
 * Do not call set_op_context_export() here: that symbol lives in core and is
 * not reliably available to libfsalceph.so. Use get/put_gsh_export instead
 * (same pattern as FSAL_CEPH handle wire recovery).
 *
 * @param[out] export_out  Ceph export (cmount) to use
 * @param[out] held_export gsh_export to put_gsh_export() when done, or NULL
 *                         if the export came from the existing op_ctx
 */
static nfsstat4 ceph_pnfs_resolve_export(const struct pnfs_deviceid *deviceid,
					 struct ceph_export **export_out,
					 struct gsh_export **held_export)
{
	struct gsh_export *exp;
	struct ceph_export *ceph_exp;

	*held_export = NULL;

	if (op_ctx->fsal_export != NULL) {
		ceph_exp = ceph_export_from_fsal_export(op_ctx->fsal_export);
		if (ceph_exp == NULL) {
			LogCrit(COMPONENT_PNFS,
				"GETDEVICEINFO: no CEPH export in op_ctx stack");
			return NFS4ERR_SERVERFAULT;
		}
		*export_out = ceph_exp;
		return NFS4_OK;
		return NFS4_OK;
	}

	if (deviceid->device_id4 == 0 || deviceid->device_id4 > UINT16_MAX) {
		LogCrit(COMPONENT_PNFS,
			"GETDEVICEINFO with no export in op_ctx and invalid device_id4=%u",
			deviceid->device_id4);
		return NFS4ERR_INVAL;
	}

	exp = get_gsh_export((uint16_t)deviceid->device_id4);
	if (exp == NULL) {
		LogCrit(COMPONENT_PNFS,
			"GETDEVICEINFO export_id %u not found",
			deviceid->device_id4);
		return NFS4ERR_NOENT;
	}

	if (exp->fsal_export == NULL) {
		LogCrit(COMPONENT_PNFS,
			"GETDEVICEINFO export_id %u has no fsal_export",
			deviceid->device_id4);
		put_gsh_export(exp);
		return NFS4ERR_SERVERFAULT;
	}

	/* Walk MDCACHE (etc.) down to FSAL_CEPH. */
	ceph_exp = ceph_export_from_fsal_export(exp->fsal_export);
	if (ceph_exp == NULL) {
		LogCrit(COMPONENT_PNFS,
			"GETDEVICEINFO export_id %u has no CEPH FSAL in stack",
			deviceid->device_id4);
		put_gsh_export(exp);
		return NFS4ERR_SERVERFAULT;
	}
	if (ceph_exp->cmount == NULL) {
		LogCrit(COMPONENT_PNFS,
			"GETDEVICEINFO export_id %u CEPH cmount is NULL",
			deviceid->device_id4);
		put_gsh_export(exp);
		return NFS4ERR_SERVERFAULT;
	}
	*export_out = ceph_exp;

	*held_export = exp;
	LogDebug(COMPONENT_PNFS,
		 "GETDEVICEINFO using export_id %u cmount=%p",
		 deviceid->device_id4,  ceph_exp->cmount);
	return NFS4_OK;
}

/**
 * @brief Describe a Ceph striping pattern (module-level GETDEVICEINFO)
 *
 * Files layout only; CRUSH is aperiodic so we emit a fixed pattern.
 * Modern Ganesha puts getdeviceinfo on fsal_ops (module), not export_ops.
 * The active export (cmount) is taken from op_ctx.
 *
 * @return Valid error codes in RFC 5661, p. 365.
 */
static nfsstat4 getdeviceinfo(struct fsal_module *fsal_hdl, XDR *da_addr_body,
			      const layouttype4 type,
			      const bitmap4 *notify_types,
			      bitmap4 *notification,
			      const struct pnfs_deviceid *deviceid)
{
	/* Active export for this request (provides cmount) */
	struct ceph_export *export = NULL;
	struct gsh_export *held_export = NULL;
	/* The number of Ceph OSDs in the cluster */
	unsigned int num_osds;
	/* deviceid.devid is the inode number; resolve to Inode * for libcephfs */
	vinodeno_t vinode;
	struct Inode *in = NULL;
	/* Structure containing the storage parameters of the file within
	   the Ceph cluster. */
	struct ceph_file_layout file_layout;
	/* Currently, all layouts have the same number of stripes */
	uint32_t stripes = BIGGEST_PATTERN;
	/* Index for iterating over stripes */
	size_t stripe = 0;
	/* Index for iterating over OSDs */
	size_t osd = 0;
	/* NFSv4 status code */
	nfsstat4 nfs_status = 0;
	int rc = 0;

	(void)fsal_hdl;
	(void)notify_types;
	(void)notification;

	/* Sanity check on type */
	if (type != LAYOUT4_NFSV4_1_FILES) {
		LogCrit(COMPONENT_PNFS, "Unsupported layout type: %x", type);
		return NFS4ERR_UNKNOWN_LAYOUTTYPE;
	}
	
	LogFullDebug(COMPONENT_PNFS,"Just before ceph_pnfs_resolve_export");
	nfs_status = ceph_pnfs_resolve_export(deviceid, &export, &held_export);
	if (nfs_status != NFS4_OK)
		return nfs_status;

	LogFullDebug(COMPONENT_PNFS,"Just after ceph_pnfs_resolve_export success and before ceph_ll_num_osds");
	num_osds = ceph_ll_num_osds(export->cmount);
	LogFullDebug(COMPONENT_PNFS,"Just after ceph_ll_num_osds and before ceph_ll_lookup_inode");

	vinode.ino.val = deviceid->devid;
	vinode.snapid.val = CEPH_NOSNAP;

	/* Modern libcephfs layout APIs take Inode *, not vinodeno_t. */
	rc = ceph_ll_lookup_inode(export->cmount, vinode.ino, &in);
	if (rc < 0) {
		LogCrit(COMPONENT_PNFS,
			"Failed to lookup inode for device %" PRIu64 ": %d",
			deviceid->devid, rc);
		nfs_status = posix2nfs4_error(-rc);
		goto out;
	}

	LogFullDebug(COMPONENT_PNFS,"Just after ceph_ll_lookup_inode and before ceph_ll_file_layout");
	/* Retrieve and calculate storage parameters of layout */
	memset(&file_layout, 0, sizeof(struct ceph_file_layout));
	if (ceph_ll_file_layout(export->cmount, in, &file_layout) != 0) {
		LogCrit(COMPONENT_PNFS, "Failed to get Ceph layout for inode");
		nfs_status = NFS4ERR_SERVERFAULT;
		goto out;
	}


	/* Cap pattern length: 1024 * 4B indices already dominate da_addr
	 * (fs_da_addr_size). Prefer at least one full Ceph stripe_count set.
	 */
	if (file_layout.fl_stripe_count > 0 &&
	    file_layout.fl_stripe_count < stripes)
		stripes = file_layout.fl_stripe_count;
	LogDebug(COMPONENT_PNFS,
		 "GETDEVICEINFO inode=%" PRIu64
		 " num_osds=%u stripes=%" PRIu32
		 " stripe_unit=%u stripe_count=%u object_size=%u",
		 deviceid->devid, num_osds, stripes,
		 file_layout.fl_stripe_unit, file_layout.fl_stripe_count,
		 file_layout.fl_object_size);

	/* As this is large, we encode as we go rather than building a
	   structure and encoding it all at once. */

	/* The first entry in the nfsv4_1_file_ds_addr4 is the array
	   of stripe indices. First we encode the count of stripes.
	   Since our pattern doesn't repeat, we have as many indices
	   as we do stripes. */

	if (!inline_xdr_u_int32_t(da_addr_body, &stripes)) {
		LogCrit(COMPONENT_PNFS,
			"Failed to encode length of stripe_indices array: %" PRIu32
			".",
			stripes);
		nfs_status = NFS4ERR_SERVERFAULT;
		goto out;
	}

	LogFullDebug(COMPONENT_PNFS,"Just after inline_xdr_u_int32_t and before calling for loop ceph_ll_get_stripe_osd");
	for (stripe = 0; stripe < stripes; stripe++) {
		int stripe_osd_i;
		uint32_t stripe_osd;

		stripe_osd_i = ceph_ll_get_stripe_osd(export->cmount, in, stripe,
						      &file_layout);
		if (stripe_osd_i < 0) {
			LogCrit(COMPONENT_PNFS,
				"Failed to retrieve OSD for stripe %zu of file %" PRIu64
				".  Error: %d",
				stripe, deviceid->devid, -stripe_osd_i);
			nfs_status = NFS4ERR_SERVERFAULT;
			goto out;
		}
		if (stripe == 0) {
			LogFullDebug(COMPONENT_PNFS,
				     "GETDEVICEINFO first stripe_osd=%d",
				     stripe_osd_i);
		}
		stripe_osd = (uint32_t)stripe_osd_i;
		if (!inline_xdr_u_int32_t(da_addr_body, &stripe_osd)) {
			LogCrit(COMPONENT_PNFS,
				"Failed to encode OSD for stripe %zu.", stripe);
			nfs_status = NFS4ERR_SERVERFAULT;
			goto out;
		}
	}

	ceph_ll_put(export->cmount, in);
	in = NULL;

	/* The number of OSDs in our cluster is the length of our
	   array of multipath_lists */

	if (!inline_xdr_u_int32_t(da_addr_body, &num_osds)) {
		LogCrit(COMPONENT_PNFS,
			"Failed to encode length of multipath_ds_list array: %u",
			num_osds);
		nfs_status = NFS4ERR_SERVERFAULT;
		goto out;
	}

	/* Since our index is the OSD number itself, we have only one
	   host per multipath_list. */

	for (osd = 0; osd < num_osds; osd++) {
		fsal_multipath_member_t host;

		memset(&host, 0, sizeof(fsal_multipath_member_t));
		host.proto = 6;
		if (ceph_ll_osdaddr(export->cmount, osd, &host.addr) < 0) {
			LogCrit(COMPONENT_PNFS,
				"Unable to get IP address for OSD %zu.", osd);
			nfs_status = NFS4ERR_SERVERFAULT;
			goto out;
		}
		host.port = 2049;
		nfs_status = FSAL_encode_v4_multipath(da_addr_body, 1, &host);
		if (nfs_status != NFS4_OK)
			goto out;
	}

	nfs_status = NFS4_OK;

out:
	if (in != NULL)
		ceph_ll_put(export->cmount, in);
	if (held_export != NULL)
		put_gsh_export(held_export);
	return nfs_status;
}

/**
 * @brief Get list of available devices
 *
 * We do not support listing devices and just set EOF without doing
 * anything.
 *
 * @param[in]     export_pub Export handle
 * @param[in]     type      Type of layout to get devices for
 * @param[in]     cb        Function taking device ID halves
 * @param[in,out] res       In/out and output arguments of the function
 *
 * @return Valid error codes in RFC 5661, pp. 365-6.
 */

static nfsstat4 getdevicelist(struct fsal_export *export_pub, layouttype4 type,
			      void *opaque,
			      bool (*cb)(void *opaque, const uint64_t id),
			      struct fsal_getdevicelist_res *res)
{
	res->eof = true;
	return NFS4_OK;
}

/**
 * @brief Get layout types supported by export
 *
 * We just return a pointer to the single type and set the count to 1.
 *
 * @param[in]  export_pub Public export handle
 * @param[out] count      Number of layout types in array
 * @param[out] types      Static array of layout types that must not be
 *                        freed or modified and must not be dereferenced
 *                        after export reference is relinquished
 */

static void fs_layouttypes(struct fsal_export *export_pub, int32_t *count,
			   const layouttype4 **types)
{
	static const layouttype4 supported_layout_type = LAYOUT4_NFSV4_1_FILES;
	*types = &supported_layout_type;
	*count = 1;
}

/**
 * @brief Get layout block size for export
 *
 * This function just returns the Ceph default.
 *
 * @param[in] export_pub Public export handle
 *
 * @return 4 MB.
 */

static uint32_t fs_layout_blocksize(struct fsal_export *export_pub)
{
	return 0x400000;
}

/**
 * @brief Maximum number of segments we will use
 *
 * Since current clients only support 1, that's what we'll use.
 *
 * @param[in] export_pub Public export handle
 *
 * @return 1
 */
static uint32_t fs_maximum_segments(struct fsal_export *export_pub)
{
	return 1;
}

/**
 * @brief Size of the buffer needed for a loc_body
 *
 * Just a handle plus a bit.
 *
 * @param[in] export_pub Public export handle
 *
 * @return Size of the buffer needed for a loc_body
 */
static size_t fs_loc_body_size(struct fsal_export *export_pub)
{
	return 0x100;
}

/**
 * @brief Size of the buffer needed for a ds_addr
 *
 * This one is huge, due to the striping pattern.
 * Lives on fsal_ops (module), matching current Ganesha API.
 */
static size_t fs_da_addr_size(struct fsal_module *fsal_hdl)
{
	(void)fsal_hdl;
	return 0x10000;
}

/**
 * @brief Install pNFS ops on the FSAL module
 *
 * getdeviceinfo / fs_da_addr_size moved off export_ops onto fsal_ops.
 */
void fsal_ops_pnfs(struct fsal_ops *ops)
{
	ops->getdeviceinfo = getdeviceinfo;
	ops->fs_da_addr_size = fs_da_addr_size;
}

void export_ops_pnfs(struct export_ops *ops)
{
	ops->getdevicelist = getdevicelist;
	ops->fs_layouttypes = fs_layouttypes;
	ops->fs_layout_blocksize = fs_layout_blocksize;
	ops->fs_maximum_segments = fs_maximum_segments;
	ops->fs_loc_body_size = fs_loc_body_size;
}

/**
 * @brief Grant a layout segment.
 *
 * Grant a layout on a subset of a file requested.  As a special case,
 * lie and grant a whole-file layout if requested, because Linux will
 * ignore it otherwise.
 *
 * @param[in]     obj_pub  Public object handle
 * @param[out]    loc_body An XDR stream to which the FSAL must encode
 *                         the layout specific portion of the granted
 *                         layout segment.
 * @param[in]     arg      Input arguments of the function
 * @param[in,out] res      In/out and output arguments of the function
 *
 * @return Valid error codes in RFC 5661, pp. 366-7.
 */

static nfsstat4 layoutget(struct fsal_obj_handle *obj_pub, XDR *loc_body,
			  const struct fsal_layoutget_arg *arg,
			  struct fsal_layoutget_res *res)
{
	/* The private 'full' export */
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);
	/* The private 'full' object handle */
	struct ceph_handle *handle =
		container_of(obj_pub, struct ceph_handle, handle);
	/* Structure containing the storage parameters of the file within
	   the Ceph cluster. */
	struct ceph_file_layout file_layout;
	/* Width of each stripe on the file */
	uint32_t stripe_width = 0;
	/* Utility parameter */
	nfl_util4 util = 0;
	/* The last byte that can be accessed through pNFS */
	uint64_t last_possible_byte = 0;
	/* The deviceid for this layout */
	struct pnfs_deviceid deviceid = DEVICE_ID_INIT_ZERO(FSAL_ID_CEPH);
	/* NFS Status */
	nfsstat4 nfs_status = 0;
	/* DS wire handle */
	struct ds_wire ds_wire;
	/* Descriptor for DS handle */
	struct gsh_buffdesc ds_desc = { .addr = &ds_wire,
					.len = sizeof(struct ds_wire) };
	/* The smallest layout the client will accept */
	struct pnfs_segment smallest_acceptable = {
		.io_mode = res->segment.io_mode,
		.offset = res->segment.offset,
		.length = arg->minlength
	};
	struct pnfs_segment forbidden_area = { .io_mode = res->segment.io_mode,
					       .length = NFS4_UINT64_MAX };

	/* We support only LAYOUT4_NFSV4_1_FILES layouts */

	if (arg->type != LAYOUT4_NFSV4_1_FILES) {
		LogCrit(COMPONENT_PNFS, "Unsupported layout type: %x",
			arg->type);
		return NFS4ERR_UNKNOWN_LAYOUTTYPE;
	}

	/* Get basic information on the file and calculate the dimensions
	   of the layout we can support. */

	memset(&file_layout, 0, sizeof(struct ceph_file_layout));
	memset(&ds_wire, 0, sizeof(ds_wire));

	if (ceph_ll_file_layout(export->cmount, handle->i, &file_layout) !=
	    0) {
		LogCrit(COMPONENT_PNFS, "Failed to get Ceph layout");
		return NFS4ERR_SERVERFAULT;
	}
	stripe_width = file_layout.fl_stripe_unit;
	last_possible_byte =
		(BIGGEST_PATTERN * (uint64_t)stripe_width) - 1;
	forbidden_area.offset = last_possible_byte + 1;

	/* Since the Linux kernel refuses to work with any layout that
	   doesn't cover the whole file, if a whole file layout is
	   requested, lie.

	   Otherwise, make sure the required layout doesn't go beyond
	   what can be accessed through pNFS. This is a preliminary
	   check before even talking to Ceph. */
	if (!((res->segment.offset == 0) &&
	      (res->segment.length == NFS4_UINT64_MAX))) {
		if (pnfs_segments_overlap(&smallest_acceptable,
					  &forbidden_area)) {
			LogCrit(COMPONENT_PNFS,
				"Required layout extends beyond allowed region. offset: %" PRIu64
				", minlength: %" PRIu64 ".",
				res->segment.offset, arg->minlength);
			return NFS4ERR_BADLAYOUT;
		}
		res->segment.offset = 0;
		res->segment.length = stripe_width * BIGGEST_PATTERN;
	}

	LogFullDebug(COMPONENT_PNFS,
		     "will issue layout offset: %" PRIu64 " length: %" PRIu64,
		     res->segment.offset, res->segment.length);

	/* We are using sparse layouts with commit-through-DS, so our
	   utility word contains only the stripe width, our first
	   stripe is always at the beginning of the layout, and there
	   is no pattern offset. */

	if ((stripe_width & ~NFL4_UFLG_STRIPE_UNIT_SIZE_MASK) != 0) {
		LogCrit(COMPONENT_PNFS,
			"Ceph returned stripe width that is disallowed by NFS: %" PRIu32
			".",
			stripe_width);
		return NFS4ERR_SERVERFAULT;
	}
	util = stripe_width;

	/* If we have a cached capbility, use that.  Otherwise, call
	   in to Ceph. */

	PTHREAD_RWLOCK_wrlock(&handle->handle.obj_lock);
	if (res->segment.io_mode == LAYOUTIOMODE4_READ) {
		int32_t r = 0;

		if (handle->rd_issued == 0) {
#if 0
			/* (ceph part might be here: thunderbeast mbarrier1) */
			r = ceph_ll_hold_rw(export->cmount, handle->wire.vi,
					    false, initiate_recall, handle,
					    &handle->rd_serial, NULL);
#endif
			if (r < 0) {
				PTHREAD_RWLOCK_unlock(&handle->handle.obj_lock);
				return posix2nfs4_error(-r);
			}
		}
		++handle->rd_issued;
	} else {
		int32_t r = 0;

		if (handle->rw_issued == 0) {
#if 0
			r = ceph_ll_hold_rw(export->cmount, handle->wire.vi,
					    true, initiate_recall, handle,
					    &handle->rw_serial,
					    &handle->rw_max_len);
#endif
			if (r < 0) {
				PTHREAD_RWLOCK_unlock(&handle->handle.obj_lock);
				return posix2nfs4_error(-r);
			}
		}
		forbidden_area.offset = handle->rw_max_len;
		if (pnfs_segments_overlap(&smallest_acceptable,
					  &forbidden_area)) {
			PTHREAD_RWLOCK_unlock(&handle->handle.obj_lock);
			return NFS4ERR_BADLAYOUT;
		}
#if CLIENTS_WILL_ACCEPT_SEGMENTED_LAYOUTS /* sigh */
		res->segment.length =
			(handle->rw_max_len - res->segment.offset);
#endif
		++handle->rw_issued;
	}
	PTHREAD_RWLOCK_unlock(&handle->handle.obj_lock);

	/* device_id4 = export_id so GETDEVICEINFO (no PUTFH) can bind
	   op_ctx and reach the correct cmount. devid = inode so DS addr
	   can be rebuilt without storing a separate device map. */
	deviceid.device_id4 = op_ctx->ctx_export->export_id;
	deviceid.devid = handle->key.hhdl.chk_ino;

	/* We return exactly one filehandle, filling in the necessary
	   information for the DS server to speak to the Ceph OSD
	   directly. */

	ds_wire.hhdl = handle->key.hhdl;
	ds_wire.layout = file_layout;
	ds_wire.snapseq = ceph_ll_snap_seq(export->cmount, handle->i);

	nfs_status = FSAL_encode_file_layout(loc_body, &deviceid, util, 0, 0,
					     &op_ctx->ctx_export->export_id, 1,
					     &ds_desc, false);
	if (nfs_status != NFS4_OK) {
		LogCrit(COMPONENT_PNFS,
			"Failed to encode nfsv4_1_file_layout.");
		goto relinquish;
	}

	/* We grant only one segment, and we want it back when the file
	   is closed. */

	res->return_on_close = true;
	res->last_segment = true;

	return NFS4_OK;

relinquish:

	/* If we failed in encoding the lo_content, relinquish what we
	   reserved for it. */

	PTHREAD_RWLOCK_wrlock(&handle->handle.obj_lock);
	if (res->segment.io_mode == LAYOUTIOMODE4_READ) {
		if (handle->rd_issued > 0)
			--handle->rd_issued;
	} else {
		if (handle->rw_issued > 0)
			--handle->rw_issued;
	}
	PTHREAD_RWLOCK_unlock(&handle->handle.obj_lock);

	return nfs_status;
}

/**
 * @brief Potentially return one layout segment
 *
 * Since we don't make any reservations, in this version, or get any
 * pins to release, always succeed
 *
 * @param[in] obj_pub  Public object handle
 * @param[in] lrf_body Nothing for us
 * @param[in] arg      Input arguments of the function
 *
 * @return Valid error codes in RFC 5661, p. 367.
 */

static nfsstat4 layoutreturn(struct fsal_obj_handle *obj_pub, XDR *lrf_body,
			     const struct fsal_layoutreturn_arg *arg)
{
	struct ceph_handle *handle =
		container_of(obj_pub, struct ceph_handle, handle);

	(void)lrf_body;

	/* Sanity check on type */
	if (arg->lo_type != LAYOUT4_NFSV4_1_FILES) {
		LogCrit(COMPONENT_PNFS, "Unsupported layout type: %x",
			arg->lo_type);
		return NFS4ERR_UNKNOWN_LAYOUTTYPE;
	}

	if (arg->dispose) {
		PTHREAD_RWLOCK_wrlock(&handle->handle.obj_lock);
		if (arg->cur_segment.io_mode == LAYOUTIOMODE4_READ) {
			if (handle->rd_issued > 0)
				--handle->rd_issued;
		} else {
			if (handle->rw_issued > 0)
				--handle->rw_issued;
		}
		PTHREAD_RWLOCK_unlock(&handle->handle.obj_lock);
	}

	return NFS4_OK;
}

/**
 * @brief Commit a segment of a layout
 *
 * Update the size and time for a file accessed through a layout.
 *
 * @param[in]     obj_pub  Public object handle
 * @param[in]     lou_body An XDR stream containing the layout
 *                         type-specific portion of the LAYOUTCOMMIT
 *                         arguments.
 * @param[in]     arg      Input arguments of the function
 * @param[in,out] res      In/out and output arguments of the function
 *
 * @return Valid error codes in RFC 5661, p. 366.
 */

static nfsstat4 layoutcommit(struct fsal_obj_handle *obj_pub, XDR *lou_body,
			     const struct fsal_layoutcommit_arg *arg,
			     struct fsal_layoutcommit_res *res)
{
	/* The private 'full' export */
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);
	/* The private 'full' object handle */
	struct ceph_handle *handle =
		container_of(obj_pub, struct ceph_handle, handle);
	/* Old stat, so we don't truncate file or reverse time */
	struct ceph_statx stxold;
	/* new stat to set time and size */
	struct ceph_statx stxnew;
	/* Mask to determine exactly what gets set */
	int attrmask = 0;
	/* Error returns from Ceph */
	int ceph_status = 0;

	/* Sanity check on type */
	if (arg->type != LAYOUT4_NFSV4_1_FILES) {
		LogCrit(COMPONENT_PNFS, "Unsupported layout type: %x",
			arg->type);
		return NFS4ERR_UNKNOWN_LAYOUTTYPE;
	}

	memset(&stxold, 0, sizeof(stxold));
	memset(&stxnew, 0, sizeof(stxnew));

	/* A more proper and robust implementation of this would use
	   Ceph caps, but we need to hack at the client to expose
	   those before it can work. */
	ceph_status = fsal_ceph_ll_getattr(export->cmount, handle->i, &stxold,
					   CEPH_STATX_SIZE | CEPH_STATX_MTIME,
					   &op_ctx->creds);
	if (ceph_status < 0) {
		LogCrit(COMPONENT_PNFS,
			"Error %d in attempt to get attributes of file %" PRIu64
			".",
			-ceph_status, handle->key.hhdl.chk_ino);
		return posix2nfs4_error(-ceph_status);
	}

	if (arg->new_offset) {
		if (stxold.stx_size < arg->last_write + 1) {
			attrmask |= CEPH_SETATTR_SIZE;
			stxnew.stx_size = arg->last_write + 1;
			res->size_supplied = true;
			res->new_size = arg->last_write + 1;
		}
	}

	/* stx_mtime is struct timespec in modern ceph_statx */
	if (arg->time_changed &&
	    (arg->new_time.seconds > stxold.stx_mtime.tv_sec ||
	     (arg->new_time.seconds == stxold.stx_mtime.tv_sec &&
	      arg->new_time.nseconds >
		      (uint32_t)stxold.stx_mtime.tv_nsec))) {
		stxnew.stx_mtime.tv_sec = arg->new_time.seconds;
		stxnew.stx_mtime.tv_nsec = arg->new_time.nseconds;
	} else {
		if (clock_gettime(CLOCK_REALTIME, &stxnew.stx_mtime) != 0)
			return posix2nfs4_error(errno);
	}

	attrmask |= CEPH_SETATTR_MTIME;

	ceph_status = fsal_ceph_ll_setattr(export->cmount, handle->i, &stxnew,
					   attrmask, &op_ctx->creds);
	if (ceph_status < 0) {
		LogCrit(COMPONENT_PNFS,
			"Error %d in attempt to set attributes of file %" PRIu64
			".",
			-ceph_status, handle->key.hhdl.chk_ino);
		return posix2nfs4_error(-ceph_status);
	}

	/* This is likely universal for files. */

	res->commit_done = true;

	return NFS4_OK;
}

void handle_ops_pnfs(struct fsal_obj_ops *ops)
{
	ops->layoutget = layoutget;
	ops->layoutreturn = layoutreturn;
	ops->layoutcommit = layoutcommit;
}

#endif /* CEPH_PNFS */

