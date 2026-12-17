/*
 * com.ioni.kext.virtio - virtio-blk bring-up test driver (IONI, round 4).
 *
 * The vendored pmj VirtioBlockDevice (IOStorageFamily publishing layer)
 * is compiled into this kext but stays personality-dormant this round:
 * with no IOStorageFamily in the collection its nub would have no
 * client, and two drivers driving one device's virtqueues concurrently
 * is a conflict. This test driver performs the real virtio-blk datapath
 * exercise instead:
 *
 *   feature negotiation (SEG_MAX/BLK_SIZE passthrough)
 *   -> capacity readout from device config (readDeviceConfig64LE)
 *   -> one virtqueue, poll mode
 *   -> VIRTIO_BLK_T_IN: read sector 0 (16-byte request header + 512
 *      bytes device-writable + 1-byte status, chained via the vendored
 *      SSDCMultiSubrangeMemoryDescriptor)
 *   -> poll used ring -> status byte 0 (VIRTIO_BLK_S_OK) -> hexdump
 *      head of sector 0 (the FAT12/EFI partition boot sector of the
 *      ESP image QEMU attaches)
 *
 * "virtio-blk: sector 0 read ok" in the serial log = full
 * host<->guest DMA datapath confirmed.
 */

#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include "vendored/VirtioDevice.h"
#include "vendored/SSDCMultiSubrangeMemoryDescriptor.h"

#define BLK_QUEUE 0

/* virtio-blk config offsets (legacy) */
#define BLK_CFG_CAPACITY_LO 0
#define BLK_CFG_CAPACITY_HI 4
#define BLK_CFG_SEG_MAX     12

/* request header: type u32, reserved u32, sector u64 */
#define BLK_REQ_HDR_SIZE 16
#define BLK_T_IN         0   /* read */
#define BLK_T_OUT        1
#define BLK_S_OK         0

#define SECTOR_SIZE 512
#define POLL_MS     1000

#define KEXT_ENOMEM 12
#define KEXT_EIO    5

struct vblk_ops {
        void *ctx;
        uint64_t sectors;
        uint32_t sector_size;
        int (*rw)(void *ctx, int is_read, uint64_t sector, uint32_t count,
            void *buf, uint32_t *done);
};

extern "C" int vblk_register_provider(const struct vblk_ops *ops, int *out_dev);

class com_ioni_virtio_blktest : public IOService {
        OSDeclareDefaultStructors(com_ioni_virtio_blktest);

public:
        bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
        void stop(IOService * provider) APPLE_KEXT_OVERRIDE;

private:
        VirtioDevice* virtio;
        uint64_t capacity;
        IOLock* rwLock;

        static void completionAction(OSObject* target, void* ref,
            bool device_reset, uint32_t num_bytes_written);
        static void readThread(void* param0, void* param1);
        static int rwTrampoline(void* ctx, int is_read, uint64_t sector,
            uint32_t count, void* buf, uint32_t* done);
        int rwChunk(int is_read, uint64_t sector, uint32_t count,
            void* buf, uint32_t* done);
        int rwChunkLocked(int is_read, uint64_t sector, uint32_t count,
            void* buf, uint32_t* done);
        void runReadTest(void);
};

OSDefineMetaClassAndStructors(com_ioni_virtio_blktest, IOService);

/* ------------------------------------------------------------------ */

static uint32_t g_ioni_blk_unit = 0;

struct ioni_blk_ctx {
        IOBufferMemoryDescriptor* data_md;
        IOBufferMemoryDescriptor* status_md;
};

struct ioni_rw_ctx {
        uint32_t* flag;
        uint32_t* bytes;
        IOBufferMemoryDescriptor* status_md;
};

void
com_ioni_virtio_blktest::completionAction(OSObject* target, void* ref,
    bool device_reset, uint32_t num_bytes_written)
{
        com_ioni_virtio_blktest* self = (com_ioni_virtio_blktest*)target;
        ioni_blk_ctx* ctx = (ioni_blk_ctx*)ref;
        (void)self;
        if (ctx == NULL || device_reset)
                return;

        uint8_t status = *((const uint8_t*)ctx->status_md->getBytesNoCopy());
        if (status != BLK_S_OK) {
                IOLog("com.ioni.virtio.blk: sector read FAILED, device status 0x%02x\n",
                    status);
                return;
        }
        const uint8_t* sec = (const uint8_t*)ctx->data_md->getBytesNoCopy();
        IOLog("com.ioni.virtio.blk: sector 0 head: "
            "%02x %02x '%c%c' %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
            sec[0], sec[1], sec[2], sec[3], sec[4], sec[5], sec[6], sec[7],
            sec[8], sec[9], sec[10], sec[11]);
        IOLog("com.ioni.virtio.blk: sector 0 read ok (%u bytes via virtqueue, "
            "device status OK) - host<->guest DMA datapath CONFIRMED\n",
            num_bytes_written);
}

static void
rwCompletionAction(OSObject* target, void* ref,
    bool device_reset, uint32_t num_bytes_written)
{
        ioni_rw_ctx* ctx = (ioni_rw_ctx*)ref;
        (void)target;
        if (ctx == NULL || device_reset)
                return;
        uint8_t status = *((const uint8_t*)ctx->status_md->getBytesNoCopy());
        if (status == BLK_S_OK && ctx->flag)
                *ctx->flag = 1;
        if (ctx->bytes)
                *ctx->bytes = num_bytes_written;
}

int
com_ioni_virtio_blktest::rwChunk(int is_read, uint64_t sector, uint32_t count,
    void* buf, uint32_t* done)
{
        ioni_rw_ctx rwctx = { NULL, NULL, NULL };
        IOLockLock(rwLock);
        int rc = rwChunkLocked(is_read, sector, count, buf, done);
        IOLockUnlock(rwLock);
        return rc;
}

int
com_ioni_virtio_blktest::rwChunkLocked(int is_read, uint64_t sector, uint32_t count,
    void* buf, uint32_t* done)
{
        ioni_rw_ctx rwctx = { NULL, NULL, NULL };
        IOBufferMemoryDescriptor* hdr = NULL;
        IOBufferMemoryDescriptor* status = NULL;
        IOMemoryDescriptor* data = NULL;
        SSDCMemoryDescriptorSubrange ranges[2];
        SSDCMultiSubrangeMemoryDescriptor* readable = NULL;
        SSDCMultiSubrangeMemoryDescriptor* writable = NULL;
        uint32_t flag = 0;
        uint8_t* req;
        IOReturn r;
        uint32_t ms;

        if (count == 0) {
                if (done) *done = 0;
                return 0;
        }

        hdr = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, kIODirectionOut, BLK_REQ_HDR_SIZE, 0xffffffffull << 12);
        status = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, kIODirectionIn, 1, 0xffffffffull << 12);
        data = IOMemoryDescriptor::withAddressRange(
            (vm_address_t)(uintptr_t)buf, (vm_size_t)(count * SECTOR_SIZE),
            is_read ? kIODirectionIn : kIODirectionOut, kernel_task);
        if (hdr == NULL || status == NULL || data == NULL) {
                IOLog("com.ioni.virtio.blk: rw alloc failed\n");
                if (hdr) hdr->release();
                if (status) status->release();
                if (data) data->release();
                return KEXT_ENOMEM;
        }

        req = (uint8_t*)hdr->getBytesNoCopy();
        memset(req, 0, BLK_REQ_HDR_SIZE);
        req[0] = is_read ? BLK_T_IN : BLK_T_OUT;
        req[8] = (uint8_t)(sector & 0xff);
        req[9] = (uint8_t)((sector >> 8) & 0xff);
        req[10] = (uint8_t)((sector >> 16) & 0xff);
        req[11] = (uint8_t)((sector >> 24) & 0xff);

        rwctx.flag = &flag;
        rwctx.bytes = done;
        rwctx.status_md = status;

        VirtioCompletion completion = {
                .action = &rwCompletionAction,
                .target = this,
                .ref = &rwctx,
        };

        if (is_read) {
                ranges[0] = { data, 0, count * SECTOR_SIZE };
                ranges[1] = { status, 0, 1 };
                writable = SSDCMultiSubrangeMemoryDescriptor::withDescriptorRanges(
                    ranges, 2, kIODirectionIn, false);
                if (writable == NULL) {
                        hdr->release(); status->release(); data->release();
                        return KEXT_ENOMEM;
                }
                r = virtio->submitBuffersToVirtqueue(BLK_QUEUE, hdr, writable, completion);
        } else {
                ranges[0] = { hdr, 0, BLK_REQ_HDR_SIZE };
                ranges[1] = { data, 0, count * SECTOR_SIZE };
                readable = SSDCMultiSubrangeMemoryDescriptor::withDescriptorRanges(
                    ranges, 2, kIODirectionOut, false);
                if (readable == NULL) {
                        hdr->release(); status->release(); data->release();
                        return KEXT_ENOMEM;
                }
                r = virtio->submitBuffersToVirtqueue(BLK_QUEUE, readable, status, completion);
        }

        if (r != kIOReturnSuccess) {
                IOLog("com.ioni.virtio.blk: rw submit failed 0x%x\n", r);
                if (readable) readable->release();
                if (writable) writable->release();
                hdr->release(); status->release(); data->release();
                return KEXT_EIO;
        }

        for (ms = 0; ms < POLL_MS; ms += 10) {
                if (virtio->pollCompletedRequestsInVirtqueue(BLK_QUEUE, 1) > 0
                    && flag)
                        break;
                IOSleep(10);
        }

        if (readable) readable->release();
        if (writable) writable->release();
        hdr->release(); status->release(); data->release();

        if (!flag) {
                return KEXT_EIO;
        }
        if (done) *done = count;
        return 0;
}

int
com_ioni_virtio_blktest::rwTrampoline(void* ctx, int is_read, uint64_t sector,
    uint32_t count, void* buf, uint32_t* done)
{
        com_ioni_virtio_blktest* self = (com_ioni_virtio_blktest*)ctx;
        return self->rwChunk(is_read, sector, count, buf, done);
}

void
com_ioni_virtio_blktest::runReadTest(void)
{
        /* 512-byte data + 1-byte status, device-writable; 16-byte request
         * header, device-readable. The two writable buffers are chained
         * with the vendored SSDC multi-subrange descriptor (upstream's own
         * mechanism for multi-buffer requests). */
        IOBufferMemoryDescriptor* data = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, kIODirectionIn, SECTOR_SIZE, 0xffffffffull << 12);
        IOBufferMemoryDescriptor* status = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, kIODirectionIn, 1, 0xffffffffull << 12);
        IOBufferMemoryDescriptor* hdr = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, kIODirectionOut, BLK_REQ_HDR_SIZE, 0xffffffffull << 12);
        if (data == NULL || status == NULL || hdr == NULL) {
                IOLog("com.ioni.virtio.blk: buffer alloc failed\n");
                if (data) data->release();
                if (status) status->release();
                if (hdr) hdr->release();
                return;
        }

        uint8_t* req = (uint8_t*)hdr->getBytesNoCopy();
        memset(req, 0, BLK_REQ_HDR_SIZE);
        req[0] = BLK_T_IN; /* little-endian u32: read */
        /* sector 0: bytes 8..15 stay zero */

        SSDCMemoryDescriptorSubrange writable[2] = {
                { data,   0, SECTOR_SIZE },
                { status, 0, 1 },
        };
        SSDCMultiSubrangeMemoryDescriptor* writable_chain =
            SSDCMultiSubrangeMemoryDescriptor::withDescriptorRanges(
                writable, 2, kIODirectionIn, false);
        if (writable_chain == NULL) {
                IOLog("com.ioni.virtio.blk: writable chain alloc failed\n");
                data->release(); status->release(); hdr->release();
                return;
        }

        ioni_blk_ctx* ctx = (ioni_blk_ctx*)IOMalloc(sizeof(*ctx));
        ctx->data_md = data;
        ctx->status_md = status;

        VirtioCompletion completion = {
                .action = &com_ioni_virtio_blktest::completionAction,
                .target = this,
                .ref = ctx,
        };
        IOReturn r = virtio->submitBuffersToVirtqueue(BLK_QUEUE, hdr,
            writable_chain, completion);
        if (r != kIOReturnSuccess) {
                IOLog("com.ioni.virtio.blk: read request submit failed 0x%x\n", r);
                writable_chain->release();
                data->release(); status->release(); hdr->release();
                IOFree(ctx, sizeof(*ctx));
                return;
        }
        IOLog("com.ioni.virtio.blk: VIRTIO_BLK_T_IN sector 0 submitted\n");

        for (unsigned ms = 0; ms < POLL_MS; ms += 10) {
                IOLog("com.ioni.virtio.blk: poll iter ms=%u\n", ms);
                if (virtio->pollCompletedRequestsInVirtqueue(BLK_QUEUE, 1) > 0)
                        break;
                IOSleep(10);
        }
        IOLog("com.ioni.virtio.blk: read poll finished\n");
}

void
com_ioni_virtio_blktest::readThread(void* param0, void* param1)
{
	com_ioni_virtio_blktest* self = (com_ioni_virtio_blktest*)param0;
        IOLog("com.ioni.virtio.blk: callout enter\n");
        self->runReadTest();
        /* thread_call callouts just return; the callout thread keeps going. */
        IOLog("com.ioni.virtio.blk: callout exit (read test done)\n");
}

bool
com_ioni_virtio_blktest::start(IOService * provider)
{
        uint32_t unit;
        int bdev;

        virtio = OSDynamicCast(VirtioDevice, provider);
        if (virtio == NULL) {
                IOLog("com.ioni.virtio.blk: provider is not a VirtioDevice\n");
                return false;
        }
        rwLock = IOLockAlloc();
        if (rwLock == NULL) {
                IOLog("com.ioni.virtio.blk: IOLockAlloc failed\n");
                return false;
        }
        /* IOService::open returns bool in xnu-12377 (true = success). */
        if (!virtio->open(this)) {
        	IOLog("com.ioni.virtio.blk: virtio->open FAILED\n");
        	return false;
        }

        virtio->resetDevice();
        uint32_t dev_features = virtio->supportedFeatures();
        uint32_t use = dev_features & ((1u << 2) | (1u << 6)); /* SEG_MAX | BLK_SIZE */
        if (!virtio->requestFeatures(use)) {
                virtio->failDevice();
                virtio->close(this);
                return false;
        }

        capacity = virtio->readDeviceConfig64LE(BLK_CFG_CAPACITY_LO);
        IOLog("com.ioni.virtio.blk: capacity %llu sectors (%llu MiB), "
            "features 0x%x->0x%x\n", capacity, capacity >> 11, dev_features, use);

        IOReturn r = virtio->setupVirtqueues(1, NULL, NULL, NULL);
        if (r != kIOReturnSuccess) {
                IOLog("com.ioni.virtio.blk: setupVirtqueues failed 0x%x\n", r);
                virtio->failDevice();
                virtio->close(this);
                return false;
        }
        virtio->setVirtqueueInterruptsEnabled(BLK_QUEUE, false);

        if (!IOService::start(provider))
                return false;

        virtio->startDevice();

        unit = g_ioni_blk_unit++;
        if (unit > 0 && capacity > 0) {
                struct vblk_ops ops = {
                        .ctx = this,
                        .sectors = capacity,
                        .sector_size = SECTOR_SIZE,
                        .rw = &com_ioni_virtio_blktest::rwTrampoline,
                };
                bdev = 0;
                r = vblk_register_provider(&ops, &bdev);
                if (r == 0) {
                        setProperty("BSD Name", "vblk0");
                        setProperty("BSD Major",
                            (unsigned long long)(((unsigned int)bdev >> 24) & 0xff), 32);
                        setProperty("BSD Minor", 0ULL, 32);
                        IOLog("com.ioni.virtio.blk: vblk0 registered "
                            "(unit %u, %llu sectors)\n", unit, capacity);
                } else {
                        IOLog("com.ioni.virtio.blk: vblk registration "
                            "failed 0x%x\n", r);
                }
                return true;
        }

        /* Kernel threads created via kernel_thread_start run their
         * continuation again after EVERY block (VM allocations block!),
         * which restarted the datapath test from the top and corrupted
         * the virtqueue state (boot 40020633051 panic: completion call
         * through a garbage action pointer). thread_call callouts run on
         * full-stack callout threads where blocking is safe. The call
         * object is intentionally not freed for this bringup stage. */
        thread_call_t tc = thread_call_allocate(
	    (thread_call_func_t)&com_ioni_virtio_blktest::readThread, (thread_call_param_t)this);
	if (tc == NULL) {
		IOLog("com.ioni.virtio.blk: thread_call_allocate failed - read test skipped\n");
		return true;
	}
	/* thread_call_enter() returns FALSE when the call was already
	 * scheduled - and on a 1-CPU TCG guest the callout thread can pick
	 * the work up immediately; DO NOT fall back to an inline run, a
	 * second execution re-posts buffers and corrupts the virtqueue
	 * (boot 40029052724). */
	(void)thread_call_enter(tc);
        return true;
}

void
com_ioni_virtio_blktest::stop(IOService * provider)
{
        IOLog("com.ioni.virtio.blk: stop\n");
        IOService::stop(provider);
}
