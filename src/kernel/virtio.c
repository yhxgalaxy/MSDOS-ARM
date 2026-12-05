/*
 * virtio-blk (MMIO) —— MSDOS-ARM 的物理磁盘层。
 * 同时支持 legacy(v1) 与 modern(v2) 两种 virtio-mmio 接口；
 * 对应原 MS-DOS 4.0 中 INT 13h / INT 25h / INT 26h 的扇区读写路径。
 */
#include "klib.h"

#define VIRTIO_MMIO_BASE 0x0a000000UL
#define VIRTIO_MMIO_STRIDE 0x200UL
#define VIRTIO_MMIO_SLOTS 32

/* 公共 */
#define V_MAGIC        0x000
#define V_VERSION      0x004
#define V_DEVICE_ID    0x008

/* modern (v2) 偏移 */
#define M_DEV_FEAT     0x020
#define M_DEV_FEAT_SEL 0x024
#define M_DRV_FEAT     0x030
#define M_DRV_FEAT_SEL 0x034
#define M_QUEUE_SEL    0x040
#define M_QUEUE_NUM_MAX 0x044
#define M_QUEUE_NUM    0x048
#define M_QUEUE_READY  0x050
#define M_QUEUE_NOTIFY 0x054
#define M_INT_STATUS   0x060
#define M_INT_ACK      0x064
#define M_STATUS       0x070
#define M_QDESC_LO     0x080
#define M_QDESC_HI     0x084
#define M_QDRV_LO      0x090
#define M_QDRV_HI      0x094
#define M_QDEV_LO      0x0a0
#define M_QDEV_HI      0x0a4

/* legacy (v1) 偏移 */
#define L_GUEST_FEAT   0x020
#define L_PAGE_SIZE    0x028
#define L_QUEUE_SEL    0x030
#define L_QUEUE_NUM_MAX 0x034
#define L_QUEUE_NUM    0x038
#define L_QUEUE_ALIGN  0x03c
#define L_QUEUE_PFN    0x040
#define L_QUEUE_NOTIFY 0x050
#define L_STATUS       0x070

#define VIRT_CONFIG    0x100

#define ST_ACK       1
#define ST_DRIVER    2
#define ST_FEAT_OK   8
#define ST_DRIVER_OK 4

#define VIRTIO_BLK_T_IN  0
#define VIRTIO_BLK_T_OUT 1

#define QNUM 8

struct vdesc { uint64_t addr; uint32_t len; uint16_t flags; uint16_t next; };
struct vring_avail { uint16_t flags, idx; uint16_t ring[QNUM]; uint16_t used_event; };
struct vring_used_elem { uint32_t id, len; };
struct vring_used { uint16_t flags, idx; struct vring_used_elem ring[QNUM]; uint16_t avail_event; };
struct vblk_req { uint32_t type, reserved; uint64_t sector; };

#define VRING_DESC_F_NEXT  1
#define VRING_DESC_F_WRITE 2

static volatile uint32_t *mmio;
static int legacy;
static uint64_t capacity;
static int ready;

static struct vdesc      desc[QNUM] __attribute__((aligned(4096)));
static struct vring_avail avail    __attribute__((aligned(4096)));
static uint8_t            legacy_page[8192] __attribute__((aligned(4096)));

static struct vdesc       *qdesc;
static struct vring_avail *qavail;
static struct vring_used  *qused;

static struct vblk_req req __attribute__((aligned(16)));
static uint8_t         status_byte __attribute__((aligned(16)));
static uint16_t        last_used;

static inline uint32_t rd(uint32_t off) { return *(volatile uint32_t *)((uintptr_t)mmio + off); }
static inline void wr(uint32_t off, uint32_t v) { *(volatile uint32_t *)((uintptr_t)mmio + off) = v; }
static inline void dmb(void) { __asm__ __volatile__("dsb sy" ::: "memory"); }

static int setup_legacy(void)
{
    wr(L_STATUS, 0);
    wr(L_STATUS, ST_ACK);
    wr(L_STATUS, ST_ACK | ST_DRIVER);

    wr(L_GUEST_FEAT, 0);                 /* 不使用任何可选特性 */
    wr(L_PAGE_SIZE, 4096);

    wr(L_QUEUE_SEL, 0);
    uint32_t qmax = rd(L_QUEUE_NUM_MAX);
    if (qmax < QNUM) { printf("[blk] legacy queue too small: %u\n", qmax); return -1; }
    wr(L_QUEUE_NUM, QNUM);
    wr(L_QUEUE_ALIGN, 4096);

    memset(legacy_page, 0, sizeof legacy_page);
    qdesc = (struct vdesc *)legacy_page;
    qavail = (struct vring_avail *)(legacy_page + sizeof(struct vdesc) * QNUM);
    qused = (struct vring_used *)(legacy_page + 4096);

    wr(L_QUEUE_PFN, (uint32_t)((uintptr_t)legacy_page >> 12));
    wr(L_STATUS, ST_ACK | ST_DRIVER | ST_DRIVER_OK);
    return 0;
}

static int setup_modern(void)
{
    wr(M_STATUS, 0);
    while (rd(M_STATUS) != 0) ;
    wr(M_STATUS, ST_ACK);
    wr(M_STATUS, ST_ACK | ST_DRIVER);

    /* 接受 VIRTIO_F_VERSION_1 */
    wr(M_DEV_FEAT_SEL, 1);
    uint32_t hi = rd(M_DEV_FEAT);
    wr(M_DRV_FEAT_SEL, 1);
    wr(M_DRV_FEAT, hi & 1u);
    wr(M_DRV_FEAT_SEL, 0);
    wr(M_DRV_FEAT, 0);

    wr(M_STATUS, ST_ACK | ST_DRIVER | ST_FEAT_OK);
    if (!(rd(M_STATUS) & ST_FEAT_OK)) { printf("[blk] modern features rejected\n"); return -1; }

    wr(M_QUEUE_SEL, 0);
    uint32_t qmax = rd(M_QUEUE_NUM_MAX);
    if (qmax < QNUM) { printf("[blk] modern queue too small: %u\n", qmax); return -1; }
    wr(M_QUEUE_NUM, QNUM);

    memset(desc, 0, sizeof desc);
    memset(&avail, 0, sizeof avail);
    memset(legacy_page, 0, 8192);
    qdesc = desc; qavail = &avail; qused = (struct vring_used *)(legacy_page + 4096);

    wr(M_QDESC_LO, (uint32_t)(uintptr_t)qdesc);
    wr(M_QDESC_HI, (uint32_t)((uintptr_t)qdesc >> 32));
    wr(M_QDRV_LO, (uint32_t)(uintptr_t)qavail);
    wr(M_QDRV_HI, (uint32_t)((uintptr_t)qavail >> 32));
    wr(M_QDEV_LO, (uint32_t)(uintptr_t)qused);
    wr(M_QDEV_HI, (uint32_t)((uintptr_t)qused >> 32));
    wr(M_QUEUE_READY, 1);
    wr(M_STATUS, ST_ACK | ST_DRIVER | ST_FEAT_OK | ST_DRIVER_OK);
    return 0;
}

int blk_init(void)
{
    for (int i = 0; i < VIRTIO_MMIO_SLOTS; i++) {
        volatile uint32_t *b = (volatile uint32_t *)(VIRTIO_MMIO_BASE + i * VIRTIO_MMIO_STRIDE);
        if (*(volatile uint32_t *)((uintptr_t)b + V_MAGIC) != 0x74726976) continue;
        if (*(volatile uint32_t *)((uintptr_t)b + V_DEVICE_ID) != 2) continue;   /* block */
        mmio = b;
        break;
    }
    if (!mmio) { printf("[blk] no virtio-blk device found\n"); return -1; }

    uint32_t ver = rd(V_VERSION);
    legacy = (ver == 1);
    printf("[blk] virtio-mmio v%u (%s) at 0x%lx\n", ver, legacy ? "legacy" : "modern",
           (unsigned long)(uintptr_t)mmio);

    int r = legacy ? setup_legacy() : setup_modern();
    if (r) return r;

    dmb();
    capacity = *(volatile uint64_t *)((uintptr_t)mmio + VIRT_CONFIG);
    ready = 1;
    printf("[blk] capacity=%lu sectors (%lu MiB)\n",
           (unsigned long)capacity, (unsigned long)(capacity >> 11));
    return 0;
}

uint64_t blk_size(void) { return capacity; }

static int do_io(uint64_t lba, void *buf, uint32_t count, int write)
{
    if (!ready) return -1;
    if (lba + count > capacity) return -1;

    req.type = write ? VIRTIO_BLK_T_OUT : VIRTIO_BLK_T_IN;
    req.reserved = 0;
    req.sector = lba;
    status_byte = 0xFF;

    qdesc[0].addr = (uint64_t)(uintptr_t)&req;
    qdesc[0].len = sizeof req;
    qdesc[0].flags = VRING_DESC_F_NEXT;
    qdesc[0].next = 1;

    qdesc[1].addr = (uint64_t)(uintptr_t)buf;
    qdesc[1].len = count * 512;
    qdesc[1].flags = VRING_DESC_F_NEXT | (write ? 0 : VRING_DESC_F_WRITE);
    qdesc[1].next = 2;

    qdesc[2].addr = (uint64_t)(uintptr_t)&status_byte;
    qdesc[2].len = 1;
    qdesc[2].flags = VRING_DESC_F_WRITE;
    qdesc[2].next = 0;

    dmb();
    qavail->ring[qavail->idx % QNUM] = 0;
    dmb();
    qavail->idx++;
    dmb();
    wr(legacy ? L_QUEUE_NOTIFY : M_QUEUE_NOTIFY, 0);

    while (qused->idx == last_used) dmb();
    last_used = qused->idx;
    dmb();

    return status_byte == 0 ? 0 : -1;
}

int blk_read(uint64_t lba, void *buf, uint32_t count)
{
    uint8_t *p = buf;
    while (count) {
        uint32_t chunk = count > 8 ? 8 : count;
        if (do_io(lba, p, chunk, 0)) return -1;
        lba += chunk; p += chunk * 512; count -= chunk;
    }
    return 0;
}

int blk_write(uint64_t lba, const void *buf, uint32_t count)
{
    const uint8_t *p = buf;
    while (count) {
        uint32_t chunk = count > 8 ? 8 : count;
        if (do_io(lba, (void *)p, chunk, 1)) return -1;
        lba += chunk; p += chunk * 512; count -= chunk;
    }
    return 0;
}
