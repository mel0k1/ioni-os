#include <libkern/libkern.h>
#include <kern/debug.h>
#include <miscfs/ionifs/ionifs.h>
#include <miscfs/ionifs/ionifs_vnops.h>
#include <miscfs/specfs/specdev.h>
#include <sys/buf.h>
#include <sys/dirent.h>
#include <sys/param.h>
#include <sys/errno.h>
#include <kern/kalloc.h>
#include <sys/mount_internal.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/ubc.h>
#include <sys/vnode_internal.h>
#include <vfs/vfs_support.h>

#define VOPFUNC int (*)(void *)
#define IONIFS_DIRSIZ(dp) \
	((sizeof(struct dirent) - (MAXNAMLEN + 1)) + (((dp)->d_namlen + 1 + 3) & ~3))

static int ionifs_lookup(struct vnop_lookup_args *ap);
static int ionifs_getattr(struct vnop_getattr_args *ap);
static int ionifs_read(struct vnop_read_args *ap);
static int ionifs_readdir(struct vnop_readdir_args *ap);
static int ionifs_reclaim(struct vnop_reclaim_args *ap);
static int ionifs_strategy(struct vnop_strategy_args *ap);
static int ionifs_pagein(struct vnop_pagein_args *ap);
static int ionifs_blockmap(struct vnop_blockmap_args *ap);

int
ionifs_node_vnode(ionifs_node_t node, vnode_t *vpp)
{
	int rvalue;
	struct vnode_fsparam vnfs_param;
	ionifs_mount_t mnt;

	if (node == NULL || vpp == NULL) {
		return EINVAL;
	}

	mnt = node->mnt;
	lck_mtx_lock(&mnt->mtx);

	if (node->vp) {
		rvalue = vnode_get(node->vp);
		if (!rvalue) {
			*vpp = node->vp;
		}
		lck_mtx_unlock(&mnt->mtx);
		return rvalue;
	}

	vnfs_param.vnfs_mp = (mount_t)node->mnt;
	vnfs_param.vnfs_vtype = (node->type == IONIFS_TYPE_DIR) ? VDIR : VREG;
	vnfs_param.vnfs_str = "ionifs";
	vnfs_param.vnfs_dvp = NULL;
	vnfs_param.vnfs_fsnode = node;
	vnfs_param.vnfs_vops = ionifs_vnodeop_p;
	vnfs_param.vnfs_markroot = (node->parent_ino == node->ino);
	vnfs_param.vnfs_marksystem = 0;
	vnfs_param.vnfs_rdev = 0;
	vnfs_param.vnfs_filesize = node->size;
	vnfs_param.vnfs_cnp = NULL;
	vnfs_param.vnfs_flags = VNFS_CANTCACHE | VNFS_NOCACHE;

	rvalue = vnode_create(VNCREATE_FLAVOR, VCREATESIZE, &vnfs_param, &node->vp);
	if (!rvalue) {
		*vpp = node->vp;
	}

	lck_mtx_unlock(&mnt->mtx);
	return rvalue;
}

int
ionifs_node_drop_vnode(ionifs_node_t node)
{
	vnode_t vp;

	if (node == NULL) {
		return EINVAL;
	}

	lck_mtx_lock(&node->mnt->mtx);
	vp = node->vp;
	node->vp = NULL;
	vnode_clearfsnode(vp);
	lck_mtx_unlock(&node->mnt->mtx);
	return 0;
}

static ionifs_node_t
ionifs_node_from_vp(vnode_t vp)
{
	return (ionifs_node_t)vp->v_data;
}

static int
ionifs_lookup(struct vnop_lookup_args *ap)
{
	vnode_t dvp;
	vnode_t *vpp;
	struct componentname *cnp;
	ionifs_node_t dnode;
	ionifs_node_t target;
	uint32_t i;
	int op;

	dvp = ap->a_dvp;
	vpp = ap->a_vpp;
	cnp = ap->a_cnp;
	op = cnp->cn_nameiop;
	dnode = ionifs_node_from_vp(dvp);
	target = NULL;

	if (op != LOOKUP) {
		return EROFS;
	}

	if (dnode->type != IONIFS_TYPE_DIR) {
		return ENOTDIR;
	}

	for (i = 0; i < dnode->nchildren; i++) {
		ionifs_node_t child = dnode->children[i];
		size_t namelen = strlen(child->name);
		if (cnp->cn_namelen == (int)namelen &&
		    strncmp(cnp->cn_nameptr, child->name, namelen) == 0) {
			target = child;
			break;
		}
	}

	if (target == NULL) {
		return ENOENT;
	}

	return ionifs_node_vnode(target, vpp);
}

static int
ionifs_getattr(struct vnop_getattr_args *ap)
{
	vnode_t vp;
	ionifs_node_t node;
	struct vnode_attr *vap;

	vp = ap->a_vp;
	node = ionifs_node_from_vp(vp);
	vap = ap->a_vap;
	bzero(vap, sizeof(*vap));
	VATTR_RETURN(vap, va_type, vp->v_type);
	VATTR_RETURN(vap, va_nlink, 1);
	VATTR_RETURN(vap, va_mode, (node->type == IONIFS_TYPE_DIR) ? (VREAD | VEXEC) : (VREAD | VWRITE | VEXEC));
	VATTR_RETURN(vap, va_uid, 0);
	VATTR_RETURN(vap, va_gid, 0);
	VATTR_RETURN(vap, va_fileid, node->ino);
	VATTR_RETURN(vap, va_total_size, node->size);
	VATTR_RETURN(vap, va_total_alloc, node->size);
	VATTR_RETURN(vap, va_data_size, node->size);
	VATTR_RETURN(vap, va_data_alloc, node->size);

	return 0;
}

static int
ionifs_read(struct vnop_read_args *ap)
{
	vnode_t vp;
	ionifs_node_t node;

	vp = ap->a_vp;
	node = ionifs_node_from_vp(vp);

	if (vp->v_type != VREG) {
		return EISDIR;
	}

	return cluster_read(vp, ap->a_uio, node->size, ap->a_ioflag);
}

static int
ionifs_readdir(struct vnop_readdir_args *ap)
{
	vnode_t vp;
	ionifs_node_t node;
	struct uio *uio;
	struct dirent dent;
	uint32_t index;
	uint32_t reclen;
	size_t namelen;
	int error;

	vp = ap->a_vp;
	node = ionifs_node_from_vp(vp);
	uio = ap->a_uio;

	if (vp->v_type != VDIR) {
		return ENOTDIR;
	}

	index = (uint32_t)uio_offset(uio);
	error = 0;
	*ap->a_numdirent = 0;

	while (index < node->nchildren) {
		ionifs_node_t child = node->children[index];
		namelen = strlen(child->name);

		memset(&dent, 0, sizeof(dent));
		dent.d_ino = child->ino;
		dent.d_seekoff = index + 1;
		dent.d_namlen = (uint16_t)namelen;
		dent.d_type = (child->type == IONIFS_TYPE_DIR) ? DT_DIR : DT_REG;
		memcpy(dent.d_name, child->name, namelen);
		reclen = IONIFS_DIRSIZ(&dent);
		dent.d_reclen = (uint16_t)reclen;

		if ((uint32_t)uio_resid(uio) < reclen) {
			break;
		}

		error = uiomove((caddr_t)&dent, (int)reclen, uio);
		if (error) {
			break;
		}

		(*ap->a_numdirent)++;
		index++;
	}

	uio_setoffset(uio, index);

	if (ap->a_eofflag != NULL) {
		*ap->a_eofflag = (index >= node->nchildren);
	}

	return error;
}

static int
ionifs_reclaim(struct vnop_reclaim_args *ap)
{
	vnode_t vp;

	vp = ap->a_vp;
	return ionifs_node_drop_vnode(ionifs_node_from_vp(vp));
}

static int
ionifs_strategy(struct vnop_strategy_args *ap)
{
	int rvalue;
	vnode_t dvp;

	dvp = vfs_devvp(buf_vnode(ap->a_bp)->v_mount);
	if (dvp) {
		rvalue = buf_strategy(dvp, ap);
		vnode_put(dvp);
	} else {
		rvalue = EIO;
	}

	return rvalue;
}

static int
ionifs_pagein(struct vnop_pagein_args *ap)
{
	ionifs_node_t node;

	node = ionifs_node_from_vp(ap->a_vp);
	return cluster_pagein(ap->a_vp, ap->a_pl, ap->a_pl_offset, ap->a_f_offset, ap->a_size, node->size, ap->a_flags);
}

static int
ionifs_blockmap(struct vnop_blockmap_args *ap)
{
	off_t foffset;
	size_t *run;
	daddr64_t *bpn;
	vnode_t vp;
	ionifs_node_t node;
	uint32_t blksize;
	uint64_t remaining;

	foffset = ap->a_foffset;
	run = ap->a_run;
	bpn = ap->a_bpn;
	vp = ap->a_vp;
	node = ionifs_node_from_vp(vp);
	blksize = vp->v_mount->mnt_devblocksize;

	if (vp->v_type != VREG) {
		return ENOTSUP;
	}

	if ((uint64_t)foffset >= node->size) {
		return EIO;
	}

	remaining = node->size - (uint64_t)foffset;
	*bpn = (daddr64_t)(node->data_lba + (uint64_t)foffset / blksize);
	*run = (size_t)remaining;
	if (ap->a_size < *run) {
		*run = ap->a_size;
	}

	return 0;
}

int(**ionifs_vnodeop_p)(void *);
const struct vnodeopv_entry_desc ionifs_vnodeop_entries[] = {
	{ .opve_op = &vnop_default_desc, .opve_impl = (VOPFUNC) vn_default_error },
	{ .opve_op = &vnop_lookup_desc, .opve_impl = (VOPFUNC) ionifs_lookup },
	{ .opve_op = &vnop_create_desc, .opve_impl = (VOPFUNC) err_create },
	{ .opve_op = &vnop_open_desc, .opve_impl = (VOPFUNC) nop_open },
	{ .opve_op = &vnop_mknod_desc, .opve_impl = (VOPFUNC) err_mknod },
	{ .opve_op = &vnop_close_desc, .opve_impl = (VOPFUNC) nop_close },
	{ .opve_op = &vnop_access_desc, .opve_impl = (VOPFUNC) err_access },
	{ .opve_op = &vnop_getattr_desc, .opve_impl = (VOPFUNC) ionifs_getattr },
	{ .opve_op = &vnop_setattr_desc, .opve_impl = (VOPFUNC) err_setattr },
	{ .opve_op = &vnop_read_desc, .opve_impl = (VOPFUNC) ionifs_read },
	{ .opve_op = &vnop_write_desc, .opve_impl = (VOPFUNC) err_write },
	{ .opve_op = &vnop_ioctl_desc, .opve_impl = (VOPFUNC) err_ioctl },
	{ .opve_op = &vnop_select_desc, .opve_impl = (VOPFUNC) err_select },
	{ .opve_op = &vnop_mmap_desc, .opve_impl = (VOPFUNC) err_mmap },
	{ .opve_op = &vnop_fsync_desc, .opve_impl = (VOPFUNC) nop_fsync },
	{ .opve_op = &vnop_remove_desc, .opve_impl = (VOPFUNC) err_remove },
	{ .opve_op = &vnop_link_desc, .opve_impl = (VOPFUNC) err_link },
	{ .opve_op = &vnop_rename_desc, .opve_impl = (VOPFUNC) err_rename },
	{ .opve_op = &vnop_mkdir_desc, .opve_impl = (VOPFUNC) err_mkdir },
	{ .opve_op = &vnop_rmdir_desc, .opve_impl = (VOPFUNC) err_rmdir },
	{ .opve_op = &vnop_symlink_desc, .opve_impl = (VOPFUNC) err_symlink },
	{ .opve_op = &vnop_readdir_desc, .opve_impl = (VOPFUNC) ionifs_readdir },
	{ .opve_op = &vnop_readlink_desc, .opve_impl = (VOPFUNC) err_readlink },
	{ .opve_op = &vnop_inactive_desc, .opve_impl = (VOPFUNC) nop_inactive },
	{ .opve_op = &vnop_reclaim_desc, .opve_impl = (VOPFUNC) ionifs_reclaim },
	{ .opve_op = &vnop_strategy_desc, .opve_impl = (VOPFUNC) ionifs_strategy },
	{ .opve_op = &vnop_pathconf_desc, .opve_impl = (VOPFUNC) err_pathconf },
	{ .opve_op = &vnop_advlock_desc, .opve_impl = (VOPFUNC) err_advlock },
	{ .opve_op = &vnop_bwrite_desc, .opve_impl = (VOPFUNC) err_bwrite },
	{ .opve_op = &vnop_pagein_desc, .opve_impl = (VOPFUNC) ionifs_pagein },
	{ .opve_op = &vnop_pageout_desc, .opve_impl = (VOPFUNC) err_pageout },
	{ .opve_op = &vnop_copyfile_desc, .opve_impl = (VOPFUNC) err_copyfile },
	{ .opve_op = &vnop_blktooff_desc, .opve_impl = (VOPFUNC) nop_blktooff },
	{ .opve_op = &vnop_offtoblk_desc, .opve_impl = (VOPFUNC) nop_offtoblk },
	{ .opve_op = &vnop_blockmap_desc, .opve_impl = (VOPFUNC) ionifs_blockmap },
	{ .opve_op = (struct vnodeop_desc *) NULL, .opve_impl = (VOPFUNC) NULL }
};

const struct vnodeopv_desc ionifs_vnodeop_opv_desc = {
	.opv_desc_vector_p = &ionifs_vnodeop_p,
	.opv_desc_ops = ionifs_vnodeop_entries
};
