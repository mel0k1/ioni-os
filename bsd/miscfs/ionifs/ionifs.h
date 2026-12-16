#ifndef _MISCFS_IONIFS_IONIFS_H_
#define _MISCFS_IONIFS_IONIFS_H_

#include <sys/cdefs.h>
#include <sys/lock.h>
#include <sys/mount.h>
#include <sys/vnode.h>

#define IONIFS_MAGIC "IONIFS01"
#define IONIFS_SECTOR_SIZE 512
#define IONIFS_INODE_SIZE 64
#define IONIFS_INODE_MAX 256
#define IONIFS_NAME_MAX 27
#define IONIFS_TYPE_DIR 1
#define IONIFS_TYPE_REG 2
#define IONIFS_DIRENT_SIZE 32

struct ionifs_superblock {
	char magic[8];
	uint32_t total_blocks;
	uint32_t inode_lba;
	uint32_t inode_count;
	uint32_t root_ino;
};

struct ionifs_disk_inode {
	uint32_t ino;
	uint32_t type;
	uint32_t size;
	uint32_t parent_ino;
	char name[28];
	uint32_t data_lba;
};

struct ionifs_disk_dirent {
	uint32_t ino;
	uint8_t nlen;
	char name[27];
};

struct ionifs_node {
	uint32_t ino;
	uint32_t type;
	uint32_t size;
	uint64_t data_lba;
	uint32_t parent_ino;
	char name[IONIFS_NAME_MAX + 1];
	struct ionifs_mount *mnt;
	struct ionifs_node **children;
	uint32_t nchildren;
	uint32_t cap;
	vnode_t vp;
};

struct ionifs_mount {
	lck_mtx_t mtx;
	struct ionifs_node *root;
	struct ionifs_node *nodes;
	uint32_t total_nodes;
};

typedef struct ionifs_node *ionifs_node_t;
typedef struct ionifs_mount *ionifs_mount_t;

int ionifs_node_vnode(ionifs_node_t node, vnode_t *vpp);
int ionifs_node_drop_vnode(ionifs_node_t node);
extern int(**ionifs_vnodeop_p)(void *);

#endif
