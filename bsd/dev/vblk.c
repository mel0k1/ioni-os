#include <sys/param.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/disk.h>
#include <sys/errno.h>
#include <sys/kernel.h>
#include <kern/kalloc.h>
#include <sys/proc.h>
#include <sys/uio.h>
#include <libkern/libkern.h>

struct vblk_ops {
	void *ctx;
	uint64_t sectors;
	uint32_t sector_size;
	int (*rw)(void *ctx, int is_read, uint64_t sector, uint32_t count, void *buf, uint32_t *done);
};

static struct vblk_ops vblk_ops = { NULL, 0, 0, NULL };
static int vblk_bmajor = -1;
static int vblk_cmajor = -1;

static int vblk_open(dev_t dev, int flags, int devtype, struct proc *p);
static int vblk_close(dev_t dev, int flags, int devtype, struct proc *p);
static void vblk_strategy(struct buf *bp);
static int vblk_ioctl(dev_t dev, u_long cmd, caddr_t data, int flag, struct proc *p);
static int vblk_psize(dev_t dev);
static int vblk_rw_uio(dev_t dev, struct uio *uio, int ioflag);

static const struct bdevsw vblk_bdevsw = {
	.d_open = vblk_open,
	.d_close = vblk_close,
	.d_strategy = vblk_strategy,
	.d_ioctl = vblk_ioctl,
	.d_dump = eno_dump,
	.d_psize = vblk_psize,
	.d_type = D_DISK,
};

static const struct cdevsw vblk_cdevsw = {
	.d_open = vblk_open,
	.d_close = vblk_close,
	.d_read = vblk_rw_uio,
	.d_write = vblk_rw_uio,
	.d_ioctl = vblk_ioctl,
	.d_stop = eno_stop,
	.d_reset = eno_reset,
	.d_ttys = NULL,
	.d_select = eno_select,
	.d_mmap = eno_mmap,
	.d_strategy = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type = D_DISK,
};

static int
vblk_open(dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	if (minor(dev) != 0 || vblk_ops.rw == NULL) {
		return ENXIO;
	}
	return 0;
}

static int
vblk_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
vblk_psize(__unused dev_t dev)
{
	if (vblk_ops.rw == NULL) {
		return -1;
	}
	return (int)(vblk_ops.sectors / (DEV_BSIZE / vblk_ops.sector_size));
}

static int
vblk_ioctl(dev_t dev, u_long cmd, caddr_t data, __unused int flag, __unused struct proc *p)
{
	uint32_t blocksize = DEV_BSIZE;
	uint64_t count;

	if (minor(dev) != 0 || vblk_ops.rw == NULL) {
		return ENXIO;
	}

	switch (cmd) {
	case DKIOCGETBLOCKSIZE:
		*(uint32_t *)data = blocksize;
		return 0;
	case DKIOCGETBLOCKCOUNT:
		count = vblk_ops.sectors * vblk_ops.sector_size / blocksize;
		*(uint64_t *)data = count;
		return 0;
	case DKIOCGETBLOCKCOUNT32:
		*(uint32_t *)data = (uint32_t)(vblk_ops.sectors * vblk_ops.sector_size / blocksize);
		return 0;
	case DKIOCISWRITABLE:
		*(uint32_t *)data = 1;
		return 0;
	default:
		return ENOTTY;
	}
}

static void
vblk_strategy(struct buf *bp)
{
	uint64_t sector;
	uint32_t count;
	uint32_t done = 0;
	uint32_t resid;
	caddr_t vaddr;
	int error;

	if (vblk_ops.rw == NULL) {
		buf_seterror(bp, ENXIO);
		buf_biodone(bp);
		return;
	}

	if (buf_map(bp, &vaddr)) {
		panic("vblk_strategy: buf_map failed");
	}

	sector = buf_blkno(bp) * (DEV_BSIZE / vblk_ops.sector_size);
	resid = buf_count(bp);
	count = resid / vblk_ops.sector_size;

	if ((uint64_t)sector + count > vblk_ops.sectors) {
		buf_seterror(bp, EINVAL);
		buf_setresid(bp, resid);
		buf_biodone(bp);
		return;
	}

	error = vblk_ops.rw(vblk_ops.ctx, buf_flags(bp) & B_READ, sector, count, vaddr, &done);
	if (error) {
		buf_seterror(bp, error);
		buf_setresid(bp, resid);
	} else {
		buf_setresid(bp, resid - done * vblk_ops.sector_size);
	}

	buf_biodone(bp);
}

static int
vblk_rw_uio(dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint32_t sector_size;
	uint32_t done;
	uint64_t sector;
	user_size_t len;
	caddr_t bounce;
	off_t pos;
	int error;

	if (minor(dev) != 0 || vblk_ops.rw == NULL) {
		return ENXIO;
	}

	sector_size = vblk_ops.sector_size;
	bounce = kalloc_data(sector_size, Z_WAITOK);
	if (bounce == NULL) {
		return ENOMEM;
	}

	error = 0;
	while (uio_resid(uio) > 0) {
		pos = uio_offset(uio);
		sector = pos / sector_size;
		if (sector >= vblk_ops.sectors) {
			break;
		}

		len = uio_curriovlen(uio);
		if (len > (user_size_t)sector_size) {
			len = sector_size;
		}
		if (pos % sector_size != 0 || len != (user_size_t)sector_size) {
			kfree_data(bounce, sector_size);
			return EINVAL;
		}

		done = 0;
		error = vblk_ops.rw(vblk_ops.ctx, uio_rw(uio) == UIO_READ, sector, 1, bounce, &done);
		if (error || done != 1) {
			error = error ? error : EIO;
			break;
		}

		if (uio_rw(uio) == UIO_READ) {
			error = uiomove(bounce, (int)len, uio);
		} else {
			error = uiomove(bounce, (int)len, uio);
			if (!error) {
				error = vblk_ops.rw(vblk_ops.ctx, 0, sector, 1, bounce, &done);
				if (error || done != 1) {
					error = error ? error : EIO;
				}
			}
		}

		if (error) {
			break;
		}
	}

	kfree_data(bounce, sector_size);
	return error;
}

int
vblk_register_provider(const struct vblk_ops *ops, dev_t *out_dev)
{
	if (ops == NULL || ops->rw == NULL || ops->sector_size == 0 || ops->sectors == 0) {
		return EINVAL;
	}

	if (vblk_bmajor < 0) {
		vblk_bmajor = bdevsw_add(-1, &vblk_bdevsw);
		if (vblk_bmajor < 0) {
			printf("vblk: bdevsw_add failed\n");
			return ENXIO;
		}
		vblk_cmajor = cdevsw_add_with_bdev(-1, &vblk_cdevsw, vblk_bmajor);
		if (vblk_cmajor < 0) {
			printf("vblk: cdevsw_add failed\n");
			vblk_bmajor = -1;
			return ENXIO;
		}
	}

	vblk_ops = *ops;
	if (out_dev != NULL) {
		*out_dev = makedev(vblk_bmajor, 0);
	}

	printf("vblk: provider registered, %llu sectors of %u bytes, bdev major %d\n",
	    (unsigned long long)ops->sectors, ops->sector_size, vblk_bmajor);
	return 0;
}
