#include <kern/assert.h>
#include <kern/debug.h>
#include <libkern/libkern.h>
#include <miscfs/ionifs/ionifs.h>
#include <miscfs/ionifs/ionifs_vnops.h>
#include <miscfs/specfs/specdev.h>
#include <sys/buf.h>
#include <sys/errno.h>
#include <kern/kalloc.h>
#include <sys/lck.h>
#include <sys/malloc.h>
#include <sys/mount_internal.h>
#include <sys/systm.h>
#include <sys/vnode_internal.h>

static LCK_GRP_DECLARE(ionifs_lck_grp, "ionifs-lck");

int ionifs_mountroot(mount_t mp, vnode_t rvp, vfs_context_t ctx);
static int ionifs_unmount(struct mount *mp, int mntflags, vfs_context_t ctx);
static int ionifs_root(mount_t mp, vnode_t *vpp, vfs_context_t ctx);
static int ionifs_sync(struct mount *mp, int waitfor, vfs_context_t ctx);
static int ionifs_init(struct vfsconf *vfsc);

static uint32_t
le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int
ionifs_read_blocks(vnode_t devvp, uint32_t lba, uint32_t count, void *buf, uint32_t bufsize)
{
	int error;
	struct buf *bp;
	uint32_t left;
	uint32_t chunk;
	uint32_t lba_i;
	caddr_t src;

	if (bufsize < count * IONIFS_SECTOR_SIZE) {
		return ENOMEM;
	}

	left = count;
	lba_i = lba;
	src = NULL;
	while (left > 0) {
		chunk = left > 8 ? 8 : left;
		error = buf_bread(devvp, (daddr64_t)lba_i, chunk * IONIFS_SECTOR_SIZE, &bp);
		if (error) {
			buf_brelse(bp);
			return error;
		}
		src = (caddr_t)buf + (lba_i - lba) * IONIFS_SECTOR_SIZE;
		memcpy(src, (void *)buf_dataptr(bp), chunk * IONIFS_SECTOR_SIZE);
		buf_markclean(bp);
		buf_brelse(bp);
		left -= chunk;
		lba_i += chunk;
	}

	return 0;
}

static int
ionifs_load_tree(mount_t mp, const struct ionifs_superblock *sb, vnode_t devvp)
{
	struct ionifs_disk_inode *inodes;
	struct ionifs_disk_dirent *dirents;
	struct ionifs_node *nodes;
	uint32_t i;
	uint32_t j;
	uint32_t n;
	uint32_t data_lba;
	int error;

	if (sb->inode_count == 0 || sb->inode_count > IONIFS_INODE_MAX) {
		return EINVAL;
	}

	nodes = (struct ionifs_node *)kalloc_data(sizeof(struct ionifs_node) * sb->inode_count, Z_WAITOK | Z_ZERO);
	inodes = (struct ionifs_disk_inode *)kalloc_data(IONIFS_INODE_SIZE * sb->inode_count, Z_WAITOK);
	if (nodes == NULL || inodes == NULL) {
		kfree_data(nodes, sizeof(struct ionifs_node) * sb->inode_count);
		kfree_data(inodes, IONIFS_INODE_SIZE * sb->inode_count);
		return ENOMEM;
	}

	error = ionifs_read_blocks(devvp, sb->inode_lba, (IONIFS_INODE_SIZE * sb->inode_count + IONIFS_SECTOR_SIZE - 1) / IONIFS_SECTOR_SIZE,
	    inodes, IONIFS_INODE_SIZE * sb->inode_count);
	if (error) {
		kfree_data(nodes, sizeof(struct ionifs_node) * sb->inode_count);
		kfree_data(inodes, IONIFS_INODE_SIZE * sb->inode_count);
		return error;
	}

	for (i = 0; i < sb->inode_count; i++) {
		nodes[i].ino = le32((const uint8_t *)&inodes[i].ino);
		nodes[i].type = le32((const uint8_t *)&inodes[i].type);
		nodes[i].size = le32((const uint8_t *)&inodes[i].size);
		nodes[i].parent_ino = le32((const uint8_t *)&inodes[i].parent_ino);
		nodes[i].data_lba = le32((const uint8_t *)&inodes[i].data_lba);
		memcpy(nodes[i].name, inodes[i].name, IONIFS_NAME_MAX + 1);
		nodes[i].name[IONIFS_NAME_MAX] = '\0';
		nodes[i].mnt = (struct ionifs_mount *)mp->mnt_data;
	}

	kfree_data(inodes, IONIFS_INODE_SIZE * sb->inode_count);

	dirents = (struct ionifs_disk_dirent *)kalloc_data(IONIFS_SECTOR_SIZE * 8, Z_WAITOK);
	if (dirents == NULL) {
		kfree_data(nodes, sizeof(struct ionifs_node) * sb->inode_count);
		return ENOMEM;
	}

	for (i = 0; i < sb->inode_count; i++) {
		if (nodes[i].type != IONIFS_TYPE_DIR || nodes[i].size == 0) {
			continue;
		}
		n = nodes[i].size / IONIFS_DIRENT_SIZE;
		if (n > IONIFS_INODE_MAX) {
			n = IONIFS_INODE_MAX;
		}
		data_lba = nodes[i].data_lba;
		if (nodes[i].size > IONIFS_SECTOR_SIZE * 8) {
			continue;
		}
		error = ionifs_read_blocks(devvp, (uint32_t)data_lba, (nodes[i].size + IONIFS_SECTOR_SIZE - 1) / IONIFS_SECTOR_SIZE,
		    dirents, IONIFS_SECTOR_SIZE * 8);
		if (error) {
			kfree_data(dirents, IONIFS_SECTOR_SIZE * 8);
			kfree_data(nodes, sizeof(struct ionifs_node) * sb->inode_count);
			return error;
		}
		nodes[i].children = (struct ionifs_node **)kalloc_data(sizeof(struct ionifs_node *) * n, Z_WAITOK | Z_ZERO);
		if (nodes[i].children == NULL) {
			kfree_data(dirents, IONIFS_SECTOR_SIZE * 8);
			kfree_data(nodes, sizeof(struct ionifs_node) * sb->inode_count);
			return ENOMEM;
		}
		nodes[i].cap = n;
		for (j = 0; j < n; j++) {
			uint32_t ino = le32((const uint8_t *)&dirents[j].ino);
			uint8_t nlen = dirents[j].nlen;
			uint32_t k;
			if (ino == 0 || ino >= sb->inode_count) {
				continue;
			}
			if (nlen > IONIFS_NAME_MAX) {
				continue;
			}
			for (k = 0; k < sb->inode_count; k++) {
				if (nodes[k].ino == ino) {
					nodes[i].children[nodes[i].nchildren++] = &nodes[k];
					break;
				}
			}
		}
	}

	kfree_data(dirents, IONIFS_SECTOR_SIZE * 8);

	for (i = 0; i < sb->inode_count; i++) {
		if (nodes[i].ino == sb->root_ino) {
			((struct ionifs_mount *)mp->mnt_data)->root = &nodes[i];
			break;
		}
	}

	if (((struct ionifs_mount *)mp->mnt_data)->root == NULL) {
		for (i = 0; i < sb->inode_count; i++) {
			if (nodes[i].children) {
				kfree_data(nodes[i].children, sizeof(struct ionifs_node *) * nodes[i].cap);
			}
		}
		kfree_data(nodes, sizeof(struct ionifs_node) * sb->inode_count);
		return EINVAL;
	}

	((struct ionifs_mount *)mp->mnt_data)->total_nodes = sb->inode_count;
	((struct ionifs_mount *)mp->mnt_data)->nodes = nodes;
	return 0;
}

int
ionifs_mountroot(mount_t mp, vnode_t rvp, __unused vfs_context_t ctx)
{
	struct ionifs_superblock sb;
	struct ionifs_mount *mnt;
	uint32_t i;
	int error;

	mnt = (struct ionifs_mount *)kalloc_type(struct ionifs_mount, Z_WAITOK | Z_ZERO);
	if (mnt == NULL) {
		return ENOMEM;
	}
	mp->mnt_data = (typeof(mp->mnt_data))mnt;

	error = ionifs_read_blocks(rvp, 0, 1, &sb, sizeof(sb));
	if (error) {
		kfree_type(struct ionifs_mount, mnt);
		mp->mnt_data = NULL;
		return error;
	}

	if (memcmp(sb.magic, IONIFS_MAGIC, 8) != 0) {
		kfree_type(struct ionifs_mount, mnt);
		mp->mnt_data = NULL;
		return EINVAL;
	}

	error = ionifs_load_tree(mp, &sb, rvp);
	if (error) {
		kfree_type(struct ionifs_mount, mnt);
		mp->mnt_data = NULL;
		return error;
	}

	lck_mtx_init(&mnt->mtx, &ionifs_lck_grp, LCK_ATTR_NULL);

	printf("ionifs: root mounted, %u nodes\n", mnt->total_nodes);
	return 0;
}

static int
ionifs_free_tree(struct ionifs_mount *mnt)
{
	uint32_t i;

	if (mnt->nodes == NULL) {
		return 0;
	}
	for (i = 0; i < mnt->total_nodes; i++) {
		if (mnt->nodes[i].children) {
			kfree_data(mnt->nodes[i].children, sizeof(struct ionifs_node *) * mnt->nodes[i].cap);
		}
	}
	kfree_data(mnt->nodes, sizeof(struct ionifs_node) * mnt->total_nodes);
	mnt->nodes = NULL;
	mnt->root = NULL;
	return 0;
}

static int
ionifs_unmount(struct mount *mp, int mntflags, __unused vfs_context_t ctx)
{
	int rvalue;
	struct ionifs_mount *mnt;

	mnt = (struct ionifs_mount *)mp->mnt_data;

	rvalue = vflush(mp, NULL, (mntflags & MNT_FORCE) ? FORCECLOSE : 0);
	if (rvalue) {
		return rvalue;
	}

	lck_mtx_lock(&mnt->mtx);
	ionifs_free_tree(mnt);
	lck_mtx_unlock(&mnt->mtx);
	lck_mtx_destroy(&mnt->mtx, &ionifs_lck_grp);
	kfree_type(struct ionifs_mount, mnt);
	mp->mnt_data = NULL;
	return 0;
}

static int
ionifs_root(mount_t mp, vnode_t *vpp, __unused vfs_context_t ctx)
{
	ionifs_node_t root = ((struct ionifs_mount *)mp->mnt_data)->root;

	if (root == NULL) {
		return EINVAL;
	}
	return ionifs_node_vnode(root, vpp);
}

static int
ionifs_sync(__unused struct mount *mp, __unused int waitfor, __unused vfs_context_t ctx)
{
	return 0;
}

static int
ionifs_init(__unused struct vfsconf *vfsc)
{
	return 0;
}

struct vfsops ionifs_vfsops = {
	.vfs_unmount = ionifs_unmount,
	.vfs_root = ionifs_root,
	.vfs_sync = ionifs_sync,
	.vfs_init = ionifs_init,
};
