/* SPDX-License-Identifier: BSD-2-Clause
 *
 * M2SDR Linux Driver.
 *
 * This file is part of LiteX-M2SDR.
 *
 * Copyright (c) 2024-2026 Enjoy-Digital <enjoy-digital.fr>
 *
 */

/* ----------------------------------------------------------------------------------------------- */
/*                                        Includes                                                 */
/* ----------------------------------------------------------------------------------------------- */

/* Linux Includes */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/types.h>
#include <linux/ioctl.h>
#include <linux/init.h>
#include <linux/errno.h>
#include <linux/mm.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/time.h>
#include <linux/math64.h>
#include <linux/slab.h>
#include <linux/pci.h>
#include <linux/pci_regs.h>
#include <linux/delay.h>
#include <linux/wait.h>
#include <linux/log2.h>
#include <linux/poll.h>
#include <linux/mutex.h>
#include <linux/jiffies.h>
#include <linux/cdev.h>
#include <linux/kref.h>
#include <linux/idr.h>
#include <linux/rwsem.h>
#include <linux/platform_device.h>
#include <linux/version.h>
#include <linux/dma-mapping.h>
#include <linux/dma-map-ops.h>
#include <linux/device.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 16, 0)
#include <linux/cc_platform.h>
#endif
#include <linux/ptp_clock_kernel.h>

/* LiteX Includes */
#include "litepcie.h"
#include "csr.h"
#include "config.h"
#include "soc.h"
#include "mem.h"

/* ----------------------------------------------------------------------------------------------- */
/*                                       Defines                                                   */
/* ----------------------------------------------------------------------------------------------- */

#define LITEPCIE_NAME "m2sdr"
#define LITEPCIE_MINOR_COUNT 32

#ifndef CSR_BASE
#define CSR_BASE 0x00000000
#endif

/* Debug defines (uncomment for enabling) */
//#define DEBUG_CSR
//#define DEBUG_MSI
//#define DEBUG_POLL
//#define DEBUG_READ
//#define DEBUG_WRITE

#define LITEPCIE_SATA_SECTOR_SIZE 512U
#define LITEPCIE_SATA_DMA_BUFFER_SIZE \
	(LITEPCIE_SATA_DMA_MAX_SECTORS * LITEPCIE_SATA_SECTOR_SIZE)

#if defined(CSR_SATA_PHY_BASE) && defined(CSR_SATA_MEM2SECTOR_BASE) && defined(CSR_SATA_SECTOR2MEM_BASE)
#define LITEPCIE_HAS_SATA_DMA 1
#endif

/* SATADMA engine register offsets, relative to each engine's CSR base. The
 * layout is identical for the Mem2Sector and Sector2Mem engines (see csr.h). */
#define LITEPCIE_SATA_DMA_SECTOR_OFFSET   0x00 /* 64-bit start sector (LBA).         */
#define LITEPCIE_SATA_DMA_NSECTORS_OFFSET 0x08 /* Sector count for the transfer.     */
#define LITEPCIE_SATA_DMA_BASE_OFFSET     0x0c /* 64-bit host DMA buffer address.    */
#define LITEPCIE_SATA_DMA_START_OFFSET    0x14 /* Write 1 to start the transfer.     */
#define LITEPCIE_SATA_DMA_STATUS_BIT      0x01 /* Bit 0 of the done/error registers. */

/* External functions for LiteUART */
extern int liteuart_init(void);
extern void liteuart_exit(void);

/* -----------------------------------------------------------------------------------------------*/
/*                                 Structs and Definitions                                        */
/* -----------------------------------------------------------------------------------------------*/

struct litepcie_dma_chan {
	uint32_t base;
	uint32_t writer_interrupt;
	uint32_t reader_interrupt;
	uint32_t buf_size;    /* Per-channel DMA buffer size (bytes)  */
	uint32_t rx_per_irq;  /* Per-channel MSI divisor, writer (RX) */
	uint32_t tx_per_irq;  /* Per-channel MSI divisor, reader (TX) */
	dma_addr_t reader_handle[DMA_BUFFER_COUNT];
	dma_addr_t writer_handle[DMA_BUFFER_COUNT];
	uint32_t *reader_addr[DMA_BUFFER_COUNT];
	uint32_t *writer_addr[DMA_BUFFER_COUNT];
	int64_t reader_hw_count;
	int64_t reader_hw_count_last;
	int64_t reader_sw_count;
	int64_t writer_hw_count;
	int64_t writer_hw_count_last;
	int64_t writer_sw_count;
	uint8_t writer_enable;
	uint8_t reader_enable;
	uint8_t writer_lock;
	uint8_t reader_lock;
	uint64_t writer_level_high_water;
	uint64_t writer_overflow_events;
	uint64_t writer_overflow_buffers;
	uint64_t reader_level_high_water;
	uint64_t reader_underflow_events;
	uint64_t reader_underflow_buffers;
};

struct litepcie_chan {
	struct litepcie_device *litepcie_dev;
	struct litepcie_dma_chan dma;
	struct cdev cdev;
	struct device device;              /* chardev; its release() drops a kref */
	struct address_space *mapping;     /* for unmap_mapping_range() on removal */
	uint32_t core_base;
	wait_queue_head_t wait_rd; /* to wait for an ongoing read */
	wait_queue_head_t wait_wr; /* to wait for an ongoing write */

	int index;
	int minor;
};

/* Structure to hold the LitePCIe device information */
/* MSI numbers: LitePCIe allocates the MSIs in the sorted order of their names, so DMA n is at 2n
 * (reader) and 2n + 1 (writer) and the SATA MSIs follow the DMA ones (soc.h values for one DMA). */
#define LITEPCIE_DMA_READER_INTERRUPT(n) (2*(n) + 0)
#define LITEPCIE_DMA_WRITER_INTERRUPT(n) (2*(n) + 1)
#ifdef SATA_SECTOR2MEM_INTERRUPT
#define LITEPCIE_SATA_SECTOR2MEM_INTERRUPT(s) \
	((s)->sata_irq_base + SATA_SECTOR2MEM_INTERRUPT - 2*DMA_CHANNELS)
#endif
#ifdef SATA_MEM2SECTOR_INTERRUPT
#define LITEPCIE_SATA_MEM2SECTOR_INTERRUPT(s) \
	((s)->sata_irq_base + SATA_MEM2SECTOR_INTERRUPT - 2*DMA_CHANNELS)
#endif

struct litepcie_device {
	struct pci_dev *dev;                          /* PCI device */
	struct platform_device *uart;                 /* UART platform device */
	resource_size_t bar0_size;                    /* Size of BAR0 */
	phys_addr_t bar0_phys_addr;                   /* Physical address of BAR0 */
	uint8_t *bar0_addr;                           /* Virtual address of BAR0 */
	struct litepcie_chan chan[DMA_CHANNEL_COUNT]; /* DMA channel information */
	spinlock_t lock;                              /* Spinlock for synchronization */
	int minor_base;                               /* Base minor number for the device */
	int minor_idx;                                /* IDA allocated device index */
	int irqs;                                     /* Number of IRQs */
	int channels;                                 /* Number of DMA channels */
	int sata_irq_base;                            /* First SATA MSI (after the DMA ones) */
	struct kref ref;                              /* Allocation lifetime */
	struct rw_semaphore hw_lock;                  /* Hardware access gate */
	bool disconnected;                            /* Guarded by hw_lock */
	struct mutex sata_dma_lock;                   /* Serialize SATA userspace DMA copies */
	void *sata_dma_cpu;                           /* Coherent buffer for SATA userspace DMA */
	dma_addr_t sata_dma_handle;                   /* Bus address for SATA userspace DMA */
	size_t sata_dma_size;                         /* Size of SATA userspace DMA buffer */

	/* PTP/PTM */
	spinlock_t tmreg_lock;
	struct ptp_clock *litepcie_ptp_clock;
	struct system_time_snapshot snapshot;
	struct ptp_clock_info ptp_caps;
	u32 time_inc_nominal;                         /* Nominal time increment (Q8.24 ns/tick) */
	u64 t1_prev;
	u64 t4_prev;
};

struct litepcie_chan_priv {
	struct litepcie_chan *chan;
	bool reader;
	bool writer;
};

/*
 * A PCI device can be unbound while userspace still holds a file descriptor
 * open, so two things have to be kept apart: how long the allocation lives, and
 * how long the hardware behind it is usable.
 *
 * Lifetime is handled structurally. The device struct is refcounted and each
 * chardev holds one reference, dropped by its struct device release(). Since
 * cdev_add() takes a reference on its parent kobject, an open file descriptor
 * keeps that struct device -- and therefore this allocation -- alive on its
 * own, which is why open() and release() do no refcounting themselves.
 *
 * Usability is handled by the gate below. Every file operation that touches the
 * device runs between litepcie_enter() and litepcie_exit(); litepcie_pci_remove()
 * takes the same lock for writing once, to set `disconnected`. When that write
 * side returns, no file operation is in flight and none can start.
 */
static void litepcie_dev_free(struct kref *ref)
{
	kfree(container_of(ref, struct litepcie_device, ref));
}

static void litepcie_chan_device_release(struct device *dev)
{
	struct litepcie_chan *chan = container_of(dev, struct litepcie_chan, device);

	kref_put(&chan->litepcie_dev->ref, litepcie_dev_free);
}

/* True once the device can no longer be used: removal has disconnected it, or
 * the PCI core considers the link unusable (from error_detected() during
 * AER/DPC handling, and after a surprise removal). MMIO is not allowed while
 * offline - every read would return 0xffffffff after burning a full PCIe
 * completion timeout - so the gate below fails instead of touching the device.
 * Safe in atomic context; also used in the read()/write() wait conditions so
 * sleepers re-test it when woken. */
static bool litepcie_dev_gone(struct litepcie_device *s)
{
	return READ_ONCE(s->disconnected) || pci_channel_offline(s->dev);
}

/* Returns false with no lock held if the device is gone; the caller must then
 * fail with -ENODEV without touching anything device related.
 */
static bool litepcie_enter(struct litepcie_device *s)
{
	down_read(&s->hw_lock);
	if (litepcie_dev_gone(s)) {
		up_read(&s->hw_lock);
		return false;
	}
	return true;
}

static void litepcie_exit(struct litepcie_device *s)
{
	up_read(&s->hw_lock);
}

static int litepcie_major;
static DEFINE_IDA(litepcie_ida);

/* Runtime DMA ring geometry (defaults preserve stock high-throughput streaming -- see config.h).
 *
 * dma_buffer_count is the active host-RAM ring depth, shared by all channels: the static DMA
 * arrays are always sized to DMA_BUFFER_COUNT (max) and the loop_status arithmetic depends on one
 * depth. For low-latency timed TX lower it together with the MSI divisor, e.g.
 * dma_buffer_count=8 dma_buffer_per_irq=2.
 *
 * dma_buffer_size and dma_buffer_per_irq are PER CHANNEL (one value per DMA channel, comma
 * separated; unspecified channels keep the defaults): the buffer length and the IRQ-disable bit
 * are per-descriptor fields in hardware, so a bulk I/Q channel can keep large buffers and few
 * IRQs while a low-rate side channel runs small buffers with an MSI per buffer (a buffer
 * completes, and is seen by the host, in buf_size / byte_rate), e.g.:
 *
 *   modprobe m2sdr dma_buffer_size=8192,512 dma_buffer_per_irq=8,1
 *
 * dma_rx_buffer_per_irq / dma_tx_buffer_per_irq override dma_buffer_per_irq for one direction
 * (per DMA channel too, 0 = follow dma_buffer_per_irq). An MSI per RX buffer hands every buffer
 * to the application as soon as it is written, while TX keeps a coarser cadence, e.g.:
 *
 *   modprobe m2sdr dma_rx_buffer_per_irq=1
 *
 * All validated in litepcie_dma_check_params() at module load. */
static int dma_buffer_count = DMA_BUFFER_COUNT;
static unsigned int dma_buffer_size[DMA_CHANNEL_COUNT] = {
	[0 ... DMA_CHANNEL_COUNT - 1] = DMA_BUFFER_SIZE
};
/* Reset of the SoC at probe. Off by default: the reset also restarts the system PLL while the
 * PCIe core stays up, and the board can then send a malformed TLP to the host (fatal error at
 * the root port; hosts have locked up on it). The probe stops the DMA engines and the
 * interrupts instead. reset_at_probe=1 restores the previous behaviour. */
static bool reset_at_probe;
module_param(reset_at_probe, bool, 0444);
MODULE_PARM_DESC(reset_at_probe, "Reset the SoC at probe (default 0: stop the DMA engines and the interrupts instead)");

static unsigned int dma_buffer_per_irq[DMA_CHANNEL_COUNT] = {
	[0 ... DMA_CHANNEL_COUNT - 1] = DMA_BUFFER_PER_IRQ
};
static unsigned int dma_rx_buffer_per_irq[DMA_CHANNEL_COUNT];
static unsigned int dma_tx_buffer_per_irq[DMA_CHANNEL_COUNT];
static int dma_buffer_size_argc;
static int dma_buffer_per_irq_argc;
static int dma_rx_buffer_per_irq_argc;
static int dma_tx_buffer_per_irq_argc;
module_param(dma_buffer_count, int, 0444);
MODULE_PARM_DESC(dma_buffer_count, "Active DMA ring depth: power of two, 2..256 (default 256). Lower (e.g. 8) for low-latency timed TX.");
module_param_array(dma_buffer_size, uint, &dma_buffer_size_argc, 0444);
MODULE_PARM_DESC(dma_buffer_size,
	"Per-DMA-channel buffer size in bytes, comma separated (default "
	__stringify(DMA_BUFFER_SIZE) " for every channel)");
module_param_array(dma_buffer_per_irq, uint, &dma_buffer_per_irq_argc, 0444);
MODULE_PARM_DESC(dma_buffer_per_irq,
	"Per-DMA-channel number of buffers per MSI, comma separated; must divide dma_buffer_count "
	"and stay strictly below it (default " __stringify(DMA_BUFFER_PER_IRQ) " for every channel)");
module_param_array(dma_rx_buffer_per_irq, uint, &dma_rx_buffer_per_irq_argc, 0444);
MODULE_PARM_DESC(dma_rx_buffer_per_irq,
	"Per-DMA-channel buffers per MSI for RX (DMA writer) only, comma separated; 0 (default) "
	"follows dma_buffer_per_irq");
module_param_array(dma_tx_buffer_per_irq, uint, &dma_tx_buffer_per_irq_argc, 0444);
MODULE_PARM_DESC(dma_tx_buffer_per_irq,
	"Per-DMA-channel buffers per MSI for TX (DMA reader) only, comma separated; 0 (default) "
	"follows dma_buffer_per_irq");

/* Buffers per MSI of a channel in one direction: the direction's own value, else the shared one. */
static inline uint32_t litepcie_dma_rx_per_irq(int i)
{
	return dma_rx_buffer_per_irq[i] ? dma_rx_buffer_per_irq[i] : dma_buffer_per_irq[i];
}

static inline uint32_t litepcie_dma_tx_per_irq(int i)
{
	return dma_tx_buffer_per_irq[i] ? dma_tx_buffer_per_irq[i] : dma_buffer_per_irq[i];
}

static struct class *litepcie_class;
static dev_t litepcie_dev_t;

static uint64_t litepcie_dma_nonnegative_level(int64_t level)
{
	return level > 0 ? (uint64_t)level : 0;
}

static void litepcie_dma_update_level_stats(struct litepcie_dma_chan *dma)
{
	uint64_t writer_level;
	uint64_t reader_level;

	writer_level = litepcie_dma_nonnegative_level(
		dma->writer_hw_count - dma->writer_sw_count);
	reader_level = litepcie_dma_nonnegative_level(
		dma->reader_sw_count - dma->reader_hw_count);

	if (writer_level > dma->writer_level_high_water)
		dma->writer_level_high_water = writer_level;
	if (reader_level > dma->reader_level_high_water)
		dma->reader_level_high_water = reader_level;
}

static void litepcie_dma_clear_stats(struct litepcie_dma_chan *dma,
				     uint8_t direction)
{
	if (direction == LITEPCIE_DMA_STATS_WRITER) {
		dma->writer_level_high_water = litepcie_dma_nonnegative_level(
			dma->writer_hw_count - dma->writer_sw_count);
		dma->writer_overflow_events = 0;
		dma->writer_overflow_buffers = 0;
	} else {
		dma->reader_level_high_water = litepcie_dma_nonnegative_level(
			dma->reader_sw_count - dma->reader_hw_count);
		dma->reader_underflow_events = 0;
		dma->reader_underflow_buffers = 0;
	}
}

static int litepcie_dma_fill_stats(struct litepcie_chan *chan,
				   struct litepcie_ioctl_dma_stats *m)
{
	struct litepcie_dma_chan *dma = &chan->dma;

	if (m->direction != LITEPCIE_DMA_STATS_WRITER &&
	    m->direction != LITEPCIE_DMA_STATS_READER)
		return -EINVAL;

	litepcie_dma_update_level_stats(dma);
	if (m->clear) {
		litepcie_dma_clear_stats(dma, m->direction);
		litepcie_dma_update_level_stats(dma);
	}

	/* Geometry of this channel: the buffer size is per channel. */
	m->buffer_size = dma->buf_size;
	m->buffer_count = dma_buffer_count;
	m->reserved0 = 0;
	m->reserved1 = 0;
	memset(m->reserved, 0, sizeof(m->reserved));

	if (m->direction == LITEPCIE_DMA_STATS_WRITER) {
		m->hw_count = dma->writer_hw_count;
		m->sw_count = dma->writer_sw_count;
		m->ring_level = litepcie_dma_nonnegative_level(
			dma->writer_hw_count - dma->writer_sw_count);
		m->ring_high_water = dma->writer_level_high_water;
		m->overflow_events = dma->writer_overflow_events;
		m->overflow_buffers = dma->writer_overflow_buffers;
		m->underflow_events = 0;
		m->underflow_buffers = 0;
	} else {
		m->hw_count = dma->reader_hw_count;
		m->sw_count = dma->reader_sw_count;
		m->ring_level = litepcie_dma_nonnegative_level(
			dma->reader_sw_count - dma->reader_hw_count);
		m->ring_high_water = dma->reader_level_high_water;
		m->overflow_events = 0;
		m->overflow_buffers = 0;
		m->underflow_events = dma->reader_underflow_events;
		m->underflow_buffers = dma->reader_underflow_buffers;
	}

	return 0;
}

/* ----------------------------------------------------------------------------------------------- */
/*                               LitePCIe CSR Access                                               */
/* ----------------------------------------------------------------------------------------------- */

/* Function to read a 32-bit value from a LitePCIe device register */
static inline uint32_t litepcie_readl(struct litepcie_device *s, uint32_t addr)
{
	uint32_t val;

	val = readl(s->bar0_addr + addr - CSR_BASE);
#ifdef DEBUG_CSR
	dev_dbg(&s->dev->dev, "csr_read: 0x%08x @ 0x%08x", val, addr);
#endif
	return val;
}

/* Function to write a 32-bit value to a LitePCIe device register */
static inline void litepcie_writel(struct litepcie_device *s, uint32_t addr, uint32_t val)
{
#ifdef DEBUG_CSR
	dev_dbg(&s->dev->dev, "csr_write: 0x%08x @ 0x%08x", val, addr);
#endif
	writel(val, s->bar0_addr + addr - CSR_BASE);
}

/* -----------------------------------------------------------------------------------------------*/
/*                                 Capabilities                                                   */
/* -----------------------------------------------------------------------------------------------*/

/* CSR base of DMA channel n (csr.h: fixed CSR locations of the DMA channels). */
static uint32_t litepcie_dma_base(int n)
{
	switch (n) {
#ifdef CSR_PCIE_DMA1_BASE
	case 1: return CSR_PCIE_DMA1_BASE;
#endif
#ifdef CSR_PCIE_DMA2_BASE
	case 2: return CSR_PCIE_DMA2_BASE;
#endif
#ifdef CSR_PCIE_DMA3_BASE
	case 3: return CSR_PCIE_DMA3_BASE;
#endif
	default: return CSR_PCIE_DMA0_BASE;
	}
}

/* Number of DMA channels of the gateware: capability pcie_config.dmas (number minus one, 0 on
 * the gateware without it), DMA_CHANNELS of soc.h without the field in csr.h. */
static int litepcie_dma_channels(struct litepcie_device *s)
{
	int channels = DMA_CHANNELS;
#ifdef CSR_CAPABILITY_PCIE_CONFIG_DMAS_OFFSET
	uint32_t config = litepcie_readl(s, CSR_CAPABILITY_PCIE_CONFIG_ADDR);
	int n;

	if (config != 0xffffffff) {
		channels = 1 + ((config >> CSR_CAPABILITY_PCIE_CONFIG_DMAS_OFFSET) &
			((1 << CSR_CAPABILITY_PCIE_CONFIG_DMAS_SIZE) - 1));
		/* Only the channels with a CSR location in csr.h. */
		for (n = 1; n < channels; n++)
			if (litepcie_dma_base(n) == CSR_PCIE_DMA0_BASE)
				break;
		channels = n;
	}
#endif
	if (channels > DMA_CHANNEL_COUNT)
		channels = DMA_CHANNEL_COUNT;
	return channels;
}

#ifdef LITEPCIE_HAS_SATA_DMA

/* Check if the SoC has SATA capability */
static bool litepcie_soc_has_sata(struct litepcie_device *s)
{
#ifdef CSR_CAPABILITY_FEATURES_ADDR
	u32 features = litepcie_readl(s, CSR_CAPABILITY_FEATURES_ADDR);
	bool sata_enabled =
		(features >> CSR_CAPABILITY_FEATURES_SATA_OFFSET) &
		((1U << CSR_CAPABILITY_FEATURES_SATA_SIZE) - 1);
	return sata_enabled;
#else
	/* Old bitstreams may not include the capability block; keep old behavior. */
	return false;
#endif
}

#endif

/* -----------------------------------------------------------------------------------------------*/
/*                               SATA Userspace DMA                                               */
/* -----------------------------------------------------------------------------------------------*/

#ifdef LITEPCIE_HAS_SATA_DMA

/* LiteX maps 64-bit CSRs as two 32-bit words, most-significant word first. */
static inline void litepcie_write64(struct litepcie_device *s, uint32_t addr, uint64_t val)
{
	litepcie_writel(s, addr + 0, (uint32_t)(val >> 32));
	litepcie_writel(s, addr + 4, (uint32_t)(val >>  0));
}

static int litepcie_sata_dma_alloc(struct litepcie_device *s)
{
	s->sata_dma_size = LITEPCIE_SATA_DMA_BUFFER_SIZE;
	s->sata_dma_cpu = dmam_alloc_coherent(&s->dev->dev, s->sata_dma_size,
					      &s->sata_dma_handle,
					      GFP_KERNEL | GFP_DMA32);
	if (!s->sata_dma_cpu) {
		s->sata_dma_size = 0;
		dev_warn(&s->dev->dev, "Failed to allocate SATA userspace DMA buffer\n");
		return -ENOMEM;
	}

	if (upper_32_bits(s->sata_dma_handle)) {
		dev_warn(&s->dev->dev,
			 "SATA userspace DMA buffer above 4GiB: 0x%llx\n",
			 (unsigned long long)s->sata_dma_handle);
		dmam_free_coherent(&s->dev->dev, s->sata_dma_size,
				   s->sata_dma_cpu, s->sata_dma_handle);
		s->sata_dma_cpu = NULL;
		s->sata_dma_handle = 0;
		s->sata_dma_size = 0;
		return -EIO;
	}

	dev_info(&s->dev->dev,
		 "SATA userspace DMA buffer: %zu bytes @ 0x%llx\n",
		 s->sata_dma_size, (unsigned long long)s->sata_dma_handle);
	return 0;
}

static int litepcie_sata_wait_done(struct litepcie_device *s,
				   uint32_t done_addr, uint32_t error_addr,
				   int timeout_ms)
{
	unsigned long deadline = 0;
	unsigned int spins = 0;

	/* timeout_ms < 0 means wait forever. */
	if (timeout_ms >= 0)
		deadline = jiffies + msecs_to_jiffies(timeout_ms);

	while ((litepcie_readl(s, done_addr) & LITEPCIE_SATA_DMA_STATUS_BIT) == 0) {
		if (timeout_ms >= 0 && time_after(jiffies, deadline))
			return -ETIMEDOUT;
		if (++spins < 4096) {
			cpu_relax();
		} else {
			usleep_range(50, 100);
			spins = 0;
		}
	}

	if (litepcie_readl(s, error_addr) & LITEPCIE_SATA_DMA_STATUS_BIT)
		return -EIO;

	return 0;
}

static int litepcie_sata_program_dma(struct litepcie_device *s,
				     uint32_t base, uint64_t sector,
				     uint32_t nsectors, uint64_t host_addr)
{
	litepcie_write64(s, base + LITEPCIE_SATA_DMA_SECTOR_OFFSET,   sector);
	litepcie_writel( s, base + LITEPCIE_SATA_DMA_NSECTORS_OFFSET, nsectors);
	litepcie_write64(s, base + LITEPCIE_SATA_DMA_BASE_OFFSET,     host_addr);
	wmb();
	litepcie_writel( s, base + LITEPCIE_SATA_DMA_START_OFFSET,    1);
	return 0;
}

static int litepcie_ioctl_sata_dma(struct litepcie_chan *chan,
				   struct litepcie_ioctl_sata_dma *m)
{
	struct litepcie_device *s = chan->litepcie_dev;
	uint8_t __user *user = (uint8_t __user *)(uintptr_t)m->user_addr;
	uint32_t max_sectors;
	uint32_t done = 0;
	int ret = 0;

	m->transferred = 0;
	m->status = 0;

	if (!s->sata_dma_cpu || s->sata_dma_size < LITEPCIE_SATA_SECTOR_SIZE)
		return -ENOMEM;
	if (!litepcie_soc_has_sata(s))
		return -ENODEV;
	if (!user || m->nsectors == 0)
		return -EINVAL;
	if (m->direction != LITEPCIE_SATA_DMA_HOST_TO_DEVICE &&
	    m->direction != LITEPCIE_SATA_DMA_DEVICE_TO_HOST)
		return -EINVAL;

	max_sectors = s->sata_dma_size / LITEPCIE_SATA_SECTOR_SIZE;
	if (max_sectors > LITEPCIE_SATA_DMA_MAX_SECTORS)
		max_sectors = LITEPCIE_SATA_DMA_MAX_SECTORS;

	mutex_lock(&s->sata_dma_lock);
	while (done < m->nsectors) {
		uint32_t chunk = m->nsectors - done;
		size_t bytes;

		if (chunk > max_sectors)
			chunk = max_sectors;
		bytes = (size_t)chunk * LITEPCIE_SATA_SECTOR_SIZE;

		if (m->direction == LITEPCIE_SATA_DMA_HOST_TO_DEVICE) {
			if (copy_from_user(s->sata_dma_cpu,
					   user + ((size_t)done * LITEPCIE_SATA_SECTOR_SIZE),
					   bytes)) {
				ret = -EFAULT;
				break;
			}
			wmb();
			litepcie_sata_program_dma(s, CSR_SATA_MEM2SECTOR_BASE,
						  m->sector + done, chunk,
						  s->sata_dma_handle);
			ret = litepcie_sata_wait_done(s,
				CSR_SATA_MEM2SECTOR_DONE_ADDR,
				CSR_SATA_MEM2SECTOR_ERROR_ADDR,
				m->timeout_ms);
		} else {
			litepcie_sata_program_dma(s, CSR_SATA_SECTOR2MEM_BASE,
						  m->sector + done, chunk,
						  s->sata_dma_handle);
			ret = litepcie_sata_wait_done(s,
				CSR_SATA_SECTOR2MEM_DONE_ADDR,
				CSR_SATA_SECTOR2MEM_ERROR_ADDR,
				m->timeout_ms);
			if (ret)
				break;
			rmb();
			if (copy_to_user(user + ((size_t)done * LITEPCIE_SATA_SECTOR_SIZE),
					 s->sata_dma_cpu, bytes)) {
				ret = -EFAULT;
				break;
			}
		}

		if (ret)
			break;

		done += chunk;
		m->transferred = done;
	}
	mutex_unlock(&s->sata_dma_lock);

	m->status = ret;
	return ret;
}

#else

static int litepcie_ioctl_sata_dma(struct litepcie_chan *chan,
				   struct litepcie_ioctl_sata_dma *m)
{
	(void)chan;
	m->transferred = 0;
	m->status = -ENODEV;
	return -ENODEV;
}

#endif

/* -----------------------------------------------------------------------------------------------*/
/*                               LitePCIe Interrupts                                              */
/* -----------------------------------------------------------------------------------------------*/

/* Function to enable a specific interrupt on a LitePCIe device.
 *
 * The MSI enable register is shared by all interrupt sources and the ioctl
 * paths run concurrently (e.g. one thread starting the DMA writer while
 * another starts the reader), so the read-modify-write must be locked: a
 * lost update here leaves that source's hw_count frozen and its consumer
 * starving while the hardware streams normally. */
static void litepcie_enable_interrupt(struct litepcie_device *s, int irq_num)
{
	unsigned long flags;
	uint32_t v;

	spin_lock_irqsave(&s->lock, flags);

	/* Read the current interrupt enable register value */
	v = litepcie_readl(s, CSR_PCIE_MSI_ENABLE_ADDR);

	/* Set the bit corresponding to the given interrupt number */
	v |= (1 << irq_num);

	/* Write the updated value back to the register */
	litepcie_writel(s, CSR_PCIE_MSI_ENABLE_ADDR, v);

	spin_unlock_irqrestore(&s->lock, flags);
}

/* Function to disable a specific interrupt on a LitePCIe device */
static void litepcie_disable_interrupt(struct litepcie_device *s, int irq_num)
{
	unsigned long flags;
	uint32_t v;

	spin_lock_irqsave(&s->lock, flags);

	/* Read the current interrupt enable register value */
	v = litepcie_readl(s, CSR_PCIE_MSI_ENABLE_ADDR);

	/* Clear the bit corresponding to the given interrupt number */
	v &= ~(1 << irq_num);

	/* Write the updated value back to the register */
	litepcie_writel(s, CSR_PCIE_MSI_ENABLE_ADDR, v);

	spin_unlock_irqrestore(&s->lock, flags);
}

/* -----------------------------------------------------------------------------------------------*/
/*                               LitePCIe DMAs                                                    */
/* -----------------------------------------------------------------------------------------------*/

/* Number of DMA buffers packed into a single coherent allocation.
 *
 * The DMA allocator works at page granularity, so sub-page buffers are packed
 * several per allocation. This keeps the ring dense (buffer n always starts at
 * n * buf_size), which is what read()/write() and mmap() expose to userspace,
 * and keeps every buffer inside a page (a DMA request never crosses a 4 KiB
 * boundary).
 */
static inline unsigned int litepcie_dma_bufs_per_alloc(uint32_t buf_size)
{
	return (buf_size < PAGE_SIZE) ? PAGE_SIZE / buf_size : 1;
}

/* Total size of one direction of a channel's ring (mmap window size; always the full
 * DMA_BUFFER_COUNT static depth, of which the active ring is the first dma_buffer_count) */
static inline size_t litepcie_dma_total_size(struct litepcie_dma_chan *dmachan)
{
	return (size_t)DMA_BUFFER_COUNT * dmachan->buf_size;
}

/* Validate the DMA ring module parameters at module load, before touching any device.
 *
 * The ring needs at least two buffers so the producer/consumer half-depth margin
 * (dma_buffer_count/2) is non-zero, and each channel's IRQ must fire more than once per ring
 * traversal (dma_buffer_per_irq strictly less than the count) so the IRQ-updated hw_count never
 * lags the hardware by a full ring -- the poll-mode live cursor relies on that in-ring bound to
 * place the position unambiguously. */
static int litepcie_dma_check_params(void)
{
	int i;

	if (dma_buffer_count < 2 || dma_buffer_count > DMA_BUFFER_COUNT ||
	    (dma_buffer_count & (dma_buffer_count - 1)) != 0) {
		pr_err("dma_buffer_count=%d invalid: must be a power of two in 2..%d\n",
		       dma_buffer_count, DMA_BUFFER_COUNT);
		return -EINVAL;
	}

	for (i = 0; i < DMA_CHANNEL_COUNT; i++) {
		uint32_t size    = dma_buffer_size[i];
		uint32_t per_irq[3] = {
			dma_buffer_per_irq[i], litepcie_dma_rx_per_irq(i), litepcie_dma_tx_per_irq(i)
		};
		static const char * const per_irq_name[3] = {
			"dma_buffer_per_irq", "dma_rx_buffer_per_irq", "dma_tx_buffer_per_irq"
		};
		int k;

		if (size == 0 || size > DMA_BUFFER_SIZE_MAX ||
		    (size % DMA_BUFFER_SIZE_ALIGN)) {
			pr_err("dma_buffer_size[%d]=%u: must be a multiple of %d and <= %d\n",
			       i, size, DMA_BUFFER_SIZE_ALIGN, DMA_BUFFER_SIZE_MAX);
			return -EINVAL;
		}

		/* mmap() hands out whole pages and the ring must stay dense, so a
		 * buffer is either a multiple of a page or an exact divisor of one. */
		if (size >= PAGE_SIZE) {
			if (size % PAGE_SIZE) {
				pr_err("dma_buffer_size[%d]=%u: must be a multiple of PAGE_SIZE (%lu)\n",
				       i, size, PAGE_SIZE);
				return -EINVAL;
			}
		} else {
			if (PAGE_SIZE % size) {
				pr_err("dma_buffer_size[%d]=%u: sub-page sizes must divide PAGE_SIZE (%lu)\n",
				       i, size, PAGE_SIZE);
				return -EINVAL;
			}
			if (DMA_BUFFER_COUNT % litepcie_dma_bufs_per_alloc(size)) {
				pr_err("dma_buffer_size[%d]=%u: %u buffers per page does not divide the %d buffer ring\n",
				       i, size, litepcie_dma_bufs_per_alloc(size), DMA_BUFFER_COUNT);
				return -EINVAL;
			}
		}

		for (k = 0; k < 3; k++) {
			if (per_irq[k] < 1 || per_irq[k] >= (uint32_t)dma_buffer_count ||
			    (dma_buffer_count % per_irq[k]) != 0) {
				pr_err("%s[%d]=%u invalid: must divide dma_buffer_count and be strictly less than it (1..%d)\n",
				       per_irq_name[k], i, per_irq[k], dma_buffer_count / 2);
				return -EINVAL;
			}
		}
	}

	return 0;
}

/* Initialize DMA buffers for all channels */
static int litepcie_dma_init(struct litepcie_device *s)
{

	int i, j;
	struct litepcie_dma_chan *dmachan;

	if (!s)
		return -ENODEV;

	/* For each DMA channel */
	for (i = 0; i < s->channels; i++) {
		unsigned int bufs_per_alloc;
		size_t alloc_size;

		dmachan        = &s->chan[i].dma;
		bufs_per_alloc = litepcie_dma_bufs_per_alloc(dmachan->buf_size);
		alloc_size     = (size_t)dmachan->buf_size * bufs_per_alloc;

		/* For each group of DMA buffers sharing an allocation */
		for (j = 0; j < DMA_BUFFER_COUNT; j += bufs_per_alloc) {
			void *reader_addr, *writer_addr;
			dma_addr_t reader_handle, writer_handle;
			unsigned int k;

			/* Allocate reader buffer(s) */
			reader_addr = dmam_alloc_coherent(
				&s->dev->dev,
				alloc_size,
				&reader_handle,
				GFP_KERNEL);
			/* Allocate writer buffer(s) */
			writer_addr = dmam_alloc_coherent(
				&s->dev->dev,
				alloc_size,
				&writer_handle,
				GFP_KERNEL);
			/* Check allocation success */
			if (!writer_addr || !reader_addr) {
				dev_err(&s->dev->dev, "Failed to allocate DMA buffers\n");
				return -ENOMEM;
			}
			/* Split the allocation in buffers */
			for (k = 0; k < bufs_per_alloc; k++) {
				size_t offset = (size_t)k * dmachan->buf_size;

				dmachan->reader_addr[j + k]   = (uint32_t *)((u8 *)reader_addr + offset);
				dmachan->reader_handle[j + k] = reader_handle + offset;
				dmachan->writer_addr[j + k]   = (uint32_t *)((u8 *)writer_addr + offset);
				dmachan->writer_handle[j + k] = writer_handle + offset;
			}
		}
	}

	return 0;
}

/* Start DMA writer for a specific channel */
static void litepcie_dma_writer_start(struct litepcie_device *s, int chan_num)
{
	struct litepcie_dma_chan *dmachan;
	int i;

	dmachan = &s->chan[chan_num].dma;

	/* Fill DMA Writer descriptors */
	litepcie_writel(s, dmachan->base + PCIE_DMA_WRITER_ENABLE_OFFSET, 0);
	litepcie_writel(s, dmachan->base + PCIE_DMA_WRITER_TABLE_FLUSH_OFFSET, 1);
	litepcie_writel(s, dmachan->base + PCIE_DMA_WRITER_TABLE_LOOP_PROG_N_OFFSET, 0);
	for (i = 0; i < dma_buffer_count; i++) {
		/* Fill buffer size + parameters */
		litepcie_writel(s, dmachan->base + PCIE_DMA_WRITER_TABLE_VALUE_OFFSET,
#ifndef DMA_BUFFER_ALIGNED
			DMA_LAST_DISABLE |
#endif
			(!(i % dmachan->rx_per_irq == 0)) * DMA_IRQ_DISABLE | /* Generate an MSI every n buffers */
			dmachan->buf_size);
		/* Fill 32-bit Address LSB */
		litepcie_writel(s, dmachan->base + PCIE_DMA_WRITER_TABLE_VALUE_OFFSET + 4, (dmachan->writer_handle[i] >>  0) & 0xffffffff);
		/* Write descriptor (and fill 32-bit Address MSB for 64-bit mode) */
		litepcie_writel(s, dmachan->base + PCIE_DMA_WRITER_TABLE_WE_OFFSET, (dmachan->writer_handle[i] >> 32) & 0xffffffff);
	}
	litepcie_writel(s, dmachan->base + PCIE_DMA_WRITER_TABLE_LOOP_PROG_N_OFFSET, 1);

	/* Clear counters */
	dmachan->writer_hw_count = 0;
	dmachan->writer_hw_count_last = 0;
	dmachan->writer_sw_count = 0;

	/* Start DMA Writer */
	litepcie_writel(s, dmachan->base + PCIE_DMA_WRITER_ENABLE_OFFSET, 1);

	/* Arm DMA Synchronizer (RX only) only if the Reader is not active:
	 * re-arming drops `synced` and cuts the running Reader stream mid-frame
	 * (and stalls both directions until the next PPS edge). */
	if (!dmachan->reader_enable) {
		litepcie_writel(s, dmachan->base + PCIE_DMA_SYNCHRONIZER_ENABLE_OFFSET, 0b0);
		litepcie_writel(s, dmachan->base + PCIE_DMA_SYNCHRONIZER_ENABLE_OFFSET, 0b10);
	} else {
		dev_dbg(&s->dev->dev, "DMA Reader is active; skipping synchronizer re-arm in writer_start\n");
	}
}

/* Stop DMA writer for a specific channel */
static void litepcie_dma_writer_stop(struct litepcie_device *s, int chan_num)
{
	struct litepcie_dma_chan *dmachan;

	dmachan = &s->chan[chan_num].dma;

	/* Flush and stop DMA Writer */
	litepcie_writel(s, dmachan->base + PCIE_DMA_WRITER_TABLE_LOOP_PROG_N_OFFSET, 0);
	litepcie_writel(s, dmachan->base + PCIE_DMA_WRITER_TABLE_FLUSH_OFFSET, 1);
	udelay(1000);
	litepcie_writel(s, dmachan->base + PCIE_DMA_WRITER_ENABLE_OFFSET, 0);
	litepcie_writel(s, dmachan->base + PCIE_DMA_WRITER_TABLE_FLUSH_OFFSET, 1);

	/* Disable DMA Synchronizer only if the Reader is not active */
	if (!dmachan->reader_enable) {
		litepcie_writel(s, dmachan->base + PCIE_DMA_SYNCHRONIZER_BYPASS_OFFSET, 0b0);
		litepcie_writel(s, dmachan->base + PCIE_DMA_SYNCHRONIZER_ENABLE_OFFSET, 0b0);
	} else {
		dev_dbg(&s->dev->dev, "DMA Reader is active; skipping disabling synchronizer in writer_stop\n");
	}

	/* Clear counters */
	dmachan->writer_hw_count      = 0;
	dmachan->writer_hw_count_last = 0;
	dmachan->writer_sw_count      = 0;
}

/* Start DMA reader for a specific channel */
static void litepcie_dma_reader_start(struct litepcie_device *s, int chan_num)
{
	struct litepcie_dma_chan *dmachan;
	int i;

	dmachan = &s->chan[chan_num].dma;

	/* Fill DMA Reader descriptors */
	litepcie_writel(s, dmachan->base + PCIE_DMA_READER_ENABLE_OFFSET, 0);
	litepcie_writel(s, dmachan->base + PCIE_DMA_READER_TABLE_FLUSH_OFFSET, 1);
	litepcie_writel(s, dmachan->base + PCIE_DMA_READER_TABLE_LOOP_PROG_N_OFFSET, 0);
	for (i = 0; i < dma_buffer_count; i++) {
		/* Fill buffer size + parameters */
		litepcie_writel(s, dmachan->base + PCIE_DMA_READER_TABLE_VALUE_OFFSET,
#ifndef DMA_BUFFER_ALIGNED
			DMA_LAST_DISABLE |
#endif
			(!(i % dmachan->tx_per_irq == 0)) * DMA_IRQ_DISABLE | /* Generate an MSI every n buffers */
			dmachan->buf_size);
		/* Fill 32-bit Address LSB */
		litepcie_writel(s, dmachan->base + PCIE_DMA_READER_TABLE_VALUE_OFFSET + 4, (dmachan->reader_handle[i] >>  0) & 0xffffffff);
		/* Write descriptor (and fill 32-bit Address MSB for 64-bit mode) */
		litepcie_writel(s, dmachan->base + PCIE_DMA_READER_TABLE_WE_OFFSET, (dmachan->reader_handle[i] >> 32) & 0xffffffff);
	}
	litepcie_writel(s, dmachan->base + PCIE_DMA_READER_TABLE_LOOP_PROG_N_OFFSET, 1);

	/* Clear counters */
	dmachan->reader_hw_count      = 0;
	dmachan->reader_hw_count_last = 0;
	dmachan->reader_sw_count      = 0;

	/* Start DMA reader */
	litepcie_writel(s, dmachan->base + PCIE_DMA_READER_ENABLE_OFFSET, 1);

	/* Arm DMA Synchronizer (TX & RX) only if the Writer is not active:
	 * re-arming drops `synced` and cuts the running Writer stream mid-frame
	 * (and stalls both directions until the next PPS edge). */
	if (!dmachan->writer_enable) {
		litepcie_writel(s, dmachan->base + PCIE_DMA_SYNCHRONIZER_ENABLE_OFFSET, 0b0);
		litepcie_writel(s, dmachan->base + PCIE_DMA_SYNCHRONIZER_ENABLE_OFFSET, 0b01);
	} else {
		dev_dbg(&s->dev->dev, "DMA Writer is active; skipping synchronizer re-arm in reader_start\n");
	}
}

/* Stop DMA reader for a specific channel */
static void litepcie_dma_reader_stop(struct litepcie_device *s, int chan_num)
{
	struct litepcie_dma_chan *dmachan;

	dmachan = &s->chan[chan_num].dma;

	/* Flush and stop DMA reader */
	litepcie_writel(s, dmachan->base + PCIE_DMA_READER_TABLE_LOOP_PROG_N_OFFSET, 0);
	litepcie_writel(s, dmachan->base + PCIE_DMA_READER_TABLE_FLUSH_OFFSET, 1);
	udelay(1000);
	litepcie_writel(s, dmachan->base + PCIE_DMA_READER_ENABLE_OFFSET, 0);
	litepcie_writel(s, dmachan->base + PCIE_DMA_READER_TABLE_FLUSH_OFFSET, 1);

	/* Disable DMA Synchronizer only if the Writer is not active */
	if (!dmachan->writer_enable) {
		litepcie_writel(s, dmachan->base + PCIE_DMA_SYNCHRONIZER_BYPASS_OFFSET, 0b0);
		litepcie_writel(s, dmachan->base + PCIE_DMA_SYNCHRONIZER_ENABLE_OFFSET, 0b0);
	} else {
		dev_dbg(&s->dev->dev, "DMA Writer is active; skipping disabling synchronizer in reader_stop\n");
	}

	/* Clear counters */
	dmachan->reader_hw_count      = 0;
	dmachan->reader_hw_count_last = 0;
	dmachan->reader_sw_count      = 0;
}

/* Stop all DMA channels */
/* Bit 1 of a DMA engine's ENABLE register reads back the engine FSM being in its
 * IDLE state (LitePCIe exports fsm.ongoing("IDLE") there); bit 0 is the enable
 * itself. Polled at teardown to confirm no descriptor is still executing. */
#define PCIE_DMA_IDLE_STATUS            (1 << 1)
#define LITEPCIE_DMA_IDLE_POLL_US       10U
/* One descriptor is at most the buffer size, split into max_payload_size writes:
 * a couple of microseconds on a healthy Gen2 link, so this is ~100x margin. */
#define LITEPCIE_DMA_IDLE_TIMEOUT_US    1000U

/* Wait for one DMA engine to report its FSM idle after ENABLE was cleared.
 *
 * Bounded: a core that is wedged (or whose requests can no longer complete)
 * must not hold up teardown, so a timeout only warns. */
static void litepcie_dma_wait_idle(struct litepcie_device *s, uint32_t enable_addr,
				   const char *what)
{
	unsigned int i;
	uint32_t val;

	for (i = 0; i < LITEPCIE_DMA_IDLE_TIMEOUT_US / LITEPCIE_DMA_IDLE_POLL_US; i++) {
		val = litepcie_readl(s, enable_addr);

		/* Link gone: there is nothing left to wait for and nothing that
		 * could still reach the host. */
		if (val == 0xffffffff)
			return;

		if (val & PCIE_DMA_IDLE_STATUS)
			return;

		udelay(LITEPCIE_DMA_IDLE_POLL_US);
	}

	dev_warn(&s->dev->dev, "%s still busy %u us after being disabled\n",
		 what, LITEPCIE_DMA_IDLE_TIMEOUT_US);
}

/* Stop all DMA channels and wait for the engines to go idle.
 *
 * Clearing ENABLE only tells the engine to stop taking new descriptors; the one
 * being executed still runs to completion. Waiting for the idle status makes the
 * "no descriptor is in flight" precondition explicit before the caller releases
 * the coherent buffers those descriptors point at - a stale device write into
 * freed memory is an IOMMU/fabric fault, i.e. exactly the class of failure this
 * teardown path exists to avoid. */
static void litepcie_stop_dma(struct litepcie_device *s)
{
	struct litepcie_dma_chan *dmachan;
	int i;

	/* On an offline link every MMIO access burns a completion timeout and
	 * changes nothing; bus mastering is already fenced at the PCIe level. */
	if (pci_channel_offline(s->dev)) {
		dev_warn(&s->dev->dev, "Link offline, skipping DMA stop\n");
		return;
	}

	for (i = 0; i < s->channels; i++) {
		dmachan = &s->chan[i].dma;
		litepcie_writel(s, dmachan->base + PCIE_DMA_WRITER_ENABLE_OFFSET, 0b0);
		litepcie_writel(s, dmachan->base + PCIE_DMA_READER_ENABLE_OFFSET, 0b0);
	}

	/* Only an engine this driver actually started can have a descriptor in
	 * flight. Skipping the others also keeps teardown quiet and prompt on
	 * gateware predating the idle status bit, where the readback is always 0. */
	for (i = 0; i < s->channels; i++) {
		dmachan = &s->chan[i].dma;
		if (dmachan->writer_enable)
			litepcie_dma_wait_idle(s, dmachan->base + PCIE_DMA_WRITER_ENABLE_OFFSET,
					       "DMA writer");
		if (dmachan->reader_enable)
			litepcie_dma_wait_idle(s, dmachan->base + PCIE_DMA_READER_ENABLE_OFFSET,
					       "DMA reader");
	}
}

/* Interrupt handler for LitePCIe events */
static irqreturn_t litepcie_interrupt(int irq, void *data)
{
	struct litepcie_device *s = (struct litepcie_device *) data;
	struct litepcie_chan *chan;
	uint32_t loop_status;
	int64_t hw_pos;
	uint32_t clear_mask, irq_vector, irq_enable;
	int i;

	/* An offline link answers every register read with 0xffffffff, which would
	 * look like "every interrupt fired" and feed garbage loop status into the
	 * DMA counters. */
	if (pci_channel_offline(s->dev))
		return IRQ_NONE;

	/* Determine IRQ vector */
#ifdef CSR_PCIE_MSI_CLEAR_ADDR
	/* Single MSI */
	irq_vector = litepcie_readl(s, CSR_PCIE_MSI_VECTOR_ADDR);
	irq_enable = litepcie_readl(s, CSR_PCIE_MSI_ENABLE_ADDR);
#else
	/* MSI MultiVector / MSI-X */
	irq_vector = 0;
	for (i = 0; i < s->irqs; i++) {
		if (irq == pci_irq_vector(s->dev, i)) {
			irq_vector = (1 << i);
			break;
		}
	}
	irq_enable = litepcie_readl(s, CSR_PCIE_MSI_ENABLE_ADDR);
#endif

#ifdef DEBUG_MSI
	dev_dbg(&s->dev->dev, "MSI: 0x%x 0x%x\n", irq_vector, irq_enable);
#endif

	irq_vector &= irq_enable;
	clear_mask = 0;

	/* Handle DMA interrupts */
	for (i = 0; i < s->channels; i++) {
		chan = &s->chan[i];
		/* DMA reader interrupt handling */
		if (irq_vector & (1 << chan->dma.reader_interrupt)) {
			loop_status = litepcie_readl(s, chan->dma.base +
				PCIE_DMA_READER_TABLE_LOOP_STATUS_OFFSET);
			chan->dma.reader_hw_count &= ((~(dma_buffer_count - 1) << 16) & 0xffffffffffff0000);
			chan->dma.reader_hw_count |= (loop_status >> 16) * dma_buffer_count + (loop_status & 0xffff);
			if (chan->dma.reader_hw_count_last > chan->dma.reader_hw_count)
				chan->dma.reader_hw_count += (1 << (ilog2(dma_buffer_count) + 16));
			chan->dma.reader_hw_count_last = chan->dma.reader_hw_count;
			litepcie_dma_update_level_stats(&chan->dma);
#ifdef DEBUG_MSI
			dev_dbg(&s->dev->dev, "MSI DMA%d Reader buf: %lld\n", i,
				chan->dma.reader_hw_count);
#endif
			wake_up_interruptible(&chan->wait_wr);
			clear_mask |= (1 << chan->dma.reader_interrupt);
		}
		/* DMA writer interrupt handling */
		if (irq_vector & (1 << chan->dma.writer_interrupt)) {
			loop_status = litepcie_readl(s, chan->dma.base +
				PCIE_DMA_WRITER_TABLE_LOOP_STATUS_OFFSET);
			/* The loop status is the position of the last descriptor the writer executed, not
			 * a number of buffers: (index, count) is (0, 0) once the first buffer is written,
			 * and this interrupt is raised at the end of a buffer. The buffers written are
			 * one more than the position. Without the +1, each buffer was only handed to
			 * the application when the next one was complete (one buffer of RX latency).
			 * writer_hw_count_last keeps the position, to extend it beyond its 32 bits.
			 */
			hw_pos = chan->dma.writer_hw_count_last;
			hw_pos &= ((~(dma_buffer_count - 1) << 16) & 0xffffffffffff0000);
			hw_pos |= (loop_status >> 16) * dma_buffer_count + (loop_status & 0xffff);
			if (chan->dma.writer_hw_count_last > hw_pos)
				hw_pos += (1 << (ilog2(dma_buffer_count) + 16));
			chan->dma.writer_hw_count_last = hw_pos;
			chan->dma.writer_hw_count      = hw_pos + 1;
			litepcie_dma_update_level_stats(&chan->dma);
#ifdef DEBUG_MSI
			dev_dbg(&s->dev->dev, "MSI DMA%d Writer buf: %lld\n", i,
				chan->dma.writer_hw_count);
#endif
			wake_up_interruptible(&chan->wait_rd);
			clear_mask |= (1 << chan->dma.writer_interrupt);
		}
	}

	/* Handle SATA interrupts */
#ifdef SATA_SECTOR2MEM_INTERRUPT
	if (irq_vector & (1 << LITEPCIE_SATA_SECTOR2MEM_INTERRUPT(s))) {
		clear_mask |= (1 << LITEPCIE_SATA_SECTOR2MEM_INTERRUPT(s));
	}
#endif

#ifdef SATA_MEM2SECTOR_INTERRUPT
	if (irq_vector & (1 << LITEPCIE_SATA_MEM2SECTOR_INTERRUPT(s))) {
		clear_mask |= (1 << LITEPCIE_SATA_MEM2SECTOR_INTERRUPT(s));
	}
#endif

	/* Clear ALL interrupts */
#ifdef CSR_PCIE_MSI_CLEAR_ADDR
	litepcie_writel(s, CSR_PCIE_MSI_CLEAR_ADDR, clear_mask);
#endif

	return IRQ_HANDLED;
}

/* ----------------------------------------------------------------------------------------------- */
/*                                 Character Device Operations                                     */
/* ----------------------------------------------------------------------------------------------- */

static int litepcie_open(struct inode *inode, struct file *file)
{
	struct litepcie_chan *chan = container_of(inode->i_cdev, struct litepcie_chan, cdev);
	struct litepcie_device *s = chan->litepcie_dev;
	struct litepcie_chan_priv *chan_priv;

	if (!litepcie_enter(s))
		return -ENODEV;

	chan_priv = kzalloc(sizeof(*chan_priv), GFP_KERNEL);
	if (!chan_priv) {
		litepcie_exit(s);
		return -ENOMEM;
	}

	chan_priv->chan    = chan;
	file->private_data = chan_priv;

	/* Remembered so that removal can revoke any mmap of the DMA buffers. */
	chan->mapping = file->f_mapping;

	if (chan->dma.reader_enable == 0) { /* Clear only if disabled */
		chan->dma.reader_hw_count      = 0;
		chan->dma.reader_hw_count_last = 0;
		chan->dma.reader_sw_count      = 0;
	}

	if (chan->dma.writer_enable == 0) { /* Clear only if disabled */
		chan->dma.writer_hw_count      = 0;
		chan->dma.writer_hw_count_last = 0;
		chan->dma.writer_sw_count      = 0;
	}

	litepcie_exit(s);

	return 0;
}

static int litepcie_release(struct inode *inode, struct file *file)
{
	struct litepcie_chan_priv *chan_priv = file->private_data;
	struct litepcie_chan *chan = chan_priv->chan;
	struct litepcie_device *s = chan->litepcie_dev;

	/* If the device is already gone there is nothing left to quiesce, and the
	 * register writes below would touch an unmapped BAR.
	 */
	if (!litepcie_enter(s))
		goto out;

	if (chan_priv->reader) {
		/* Disable interrupt */
		litepcie_disable_interrupt(chan->litepcie_dev, chan->dma.reader_interrupt);
		/* Disable DMA */
		litepcie_dma_reader_stop(chan->litepcie_dev, chan->index);
		chan->dma.reader_lock   = 0;
		chan->dma.reader_enable = 0;
	}

	if (chan_priv->writer) {
		/* Disable interrupt */
		litepcie_disable_interrupt(chan->litepcie_dev, chan->dma.writer_interrupt);
		/* Disable DMA */
		litepcie_dma_writer_stop(chan->litepcie_dev, chan->index);
		chan->dma.writer_lock   = 0;
		chan->dma.writer_enable = 0;
	}

	litepcie_exit(s);
out:
	kfree(chan_priv);

	return 0;
}

static ssize_t litepcie_read(struct file *file, char __user *data, size_t size, loff_t *offset)
{
	size_t len;
	int i, ret;
	int overflows;

	struct litepcie_chan_priv *chan_priv = file->private_data;
	struct litepcie_chan      *chan      = chan_priv->chan;
	struct litepcie_device    *s         = chan->litepcie_dev;

	if (file->f_flags & O_NONBLOCK) {
		if (chan->dma.writer_hw_count == chan->dma.writer_sw_count)
			ret = -EAGAIN;
		else
			ret = 0;
	} else {
		/* Sleeps outside the gate: holding it across an unbounded wait would
		 * block removal. The condition tests the device-gone state so that the
		 * wake_up from litepcie_pci_remove() or from the PCIe error handler
		 * reliably ends the wait.
		 */
		ret = wait_event_interruptible(chan->wait_rd,
						   (chan->dma.writer_hw_count - chan->dma.writer_sw_count) > 0 ||
						   litepcie_dev_gone(s));
	}

	if (ret < 0)
		return ret;

	if (!litepcie_enter(s))
		return -ENODEV;

	i = 0;
	overflows = 0;
	len = size;
	while (len >= chan->dma.buf_size) {
		litepcie_dma_update_level_stats(&chan->dma);
		if ((chan->dma.writer_hw_count - chan->dma.writer_sw_count) > 0) {
			if ((chan->dma.writer_hw_count - chan->dma.writer_sw_count) > dma_buffer_count/2) {
				overflows++;
			} else {
				/* Order the buffer read after the hw_count check on
				 * weakly-ordered architectures. */
				dma_rmb();
				ret = copy_to_user(data + ((size_t)chan->dma.buf_size * i),
						   chan->dma.writer_addr[chan->dma.writer_sw_count % dma_buffer_count],
						   chan->dma.buf_size);
				if (ret) {
					litepcie_exit(s);
					return -EFAULT;
				}
			}
			len -= chan->dma.buf_size;
			chan->dma.writer_sw_count += 1;
			i++;
		} else {
			break;
		}
	}

	if (overflows) {
		chan->dma.writer_overflow_events++;
		chan->dma.writer_overflow_buffers += overflows;
		/* Ratelimited: an overrun burst fires this once per read() call, and
		 * thousands of console lines in a few seconds starve the very CPU the
		 * stream needs to catch up. The exact counts stay available through
		 * LITEPCIE_IOCTL_DMA_STATS. */
		dev_err_ratelimited(&s->dev->dev, "Reading too late, %d buffers lost\n", overflows);
	}

#ifdef DEBUG_READ
	dev_dbg(&s->dev->dev, "read: read %ld bytes out of %ld\n", size - len, size);
#endif

	litepcie_exit(s);

	return size - len;
}

static ssize_t litepcie_write(struct file *file, const char __user *data, size_t size, loff_t *offset)
{
	size_t len;
	int i, ret;
	int underflows;

	struct litepcie_chan_priv *chan_priv = file->private_data;
	struct litepcie_chan      *chan      = chan_priv->chan;
	struct litepcie_device    *s         = chan->litepcie_dev;

	if (file->f_flags & O_NONBLOCK) {
		if (chan->dma.reader_hw_count == chan->dma.reader_sw_count)
			ret = -EAGAIN;
		else
			ret = 0;
	} else {
		/* Sleeps outside the gate, as in litepcie_read(). */
		ret = wait_event_interruptible(chan->wait_wr,
						   (chan->dma.reader_sw_count - chan->dma.reader_hw_count) < dma_buffer_count/2 ||
						   litepcie_dev_gone(s));
	}

	if (ret < 0)
		return ret;

	if (!litepcie_enter(s))
		return -ENODEV;

	i          = 0;
	underflows = 0;
	len        = size;
	while (len >= chan->dma.buf_size) {
		litepcie_dma_update_level_stats(&chan->dma);
		if ((chan->dma.reader_sw_count - chan->dma.reader_hw_count) < dma_buffer_count/2) {
			if ((chan->dma.reader_sw_count - chan->dma.reader_hw_count) < 0) {
				underflows++;
			} else {
				ret = copy_from_user(chan->dma.reader_addr[chan->dma.reader_sw_count % dma_buffer_count],
							 data + ((size_t)chan->dma.buf_size * i), chan->dma.buf_size);
				if (ret) {
					litepcie_exit(s);
					return -EFAULT;
				}
				/* Make the buffer contents visible before the count
				 * update exposes them to the DMA reader. */
				dma_wmb();
			}
			len -= chan->dma.buf_size;
			chan->dma.reader_sw_count += 1;
			i++;
		} else {
			break;
		}
	}

	if (underflows) {
		chan->dma.reader_underflow_events++;
		chan->dma.reader_underflow_buffers += underflows;
		/* Ratelimited for the same reason as the read() overrun above. */
		dev_err_ratelimited(&s->dev->dev, "Writing too late, %d buffers lost\n", underflows);
	}

#ifdef DEBUG_WRITE
	dev_dbg(&s->dev->dev, "write: write %ld bytes out of %ld\n", size - len, size);
#endif

	litepcie_exit(s);

	return size - len;
}

/* Derive the PFN backing a coherent buffer CPU address. The DMA API does not
 * guarantee this is possible in general, but for the configurations reaching
 * this path (PCIe device, blocking GFP_KERNEL allocations, no per-device
 * coherent pool) the address is either vmalloc-mapped (dma-iommu remap) or in
 * the kernel linear map (dma-direct).
 */
static unsigned long litepcie_dma_buffer_pfn(void *addr)
{
	if (is_vmalloc_addr(addr))
		return vmalloc_to_pfn(addr);

	return page_to_pfn(virt_to_page(addr));
}

/* Replicate the dma_pgprot() attributes dma_mmap_coherent() would apply:
 * coherent buffers are allocated decrypted in confidential guests and
 * non-cached on platforms without cache-coherent DMA.
 */
static pgprot_t litepcie_dma_buffer_pgprot(struct device *dev, pgprot_t prot)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 16, 0)
	if (cc_platform_has(CC_ATTR_GUEST_MEM_ENCRYPT))
		prot = pgprot_decrypted(prot);
#endif
	if (!dev_is_dma_coherent(dev))
		prot = pgprot_dmacoherent(prot);

	return prot;
}

/* Map one coherent allocation (one DMA buffer, or the several sub-page buffers
 * sharing it) into one userspace VMA without using copied sub-VMAs: the PTEs
 * must be installed with PFNMAP metadata on the real VMA so munmap() can tear
 * the mapping down cleanly.
 */
static int litepcie_dma_buffer_mmap(struct device *dev, struct vm_area_struct *vma,
				    unsigned long user_addr, void *cpu_addr,
				    size_t size)
{
	unsigned long offset;
	int ret;

	if (size % PAGE_SIZE)
		return -EINVAL;

	vma->vm_page_prot = litepcie_dma_buffer_pgprot(dev, vma->vm_page_prot);

	for (offset = 0; offset < size; offset += PAGE_SIZE) {
		unsigned long pfn = litepcie_dma_buffer_pfn((u8 *)cpu_addr + offset);

		ret = remap_pfn_range(vma, user_addr + offset, pfn, PAGE_SIZE,
				      vma->vm_page_prot);
		if (ret)
			return ret;
	}

	return 0;
}

/* Memory map DMA buffers for user space access */
static int litepcie_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct litepcie_chan_priv *chan_priv = file->private_data;
	struct litepcie_chan *chan = chan_priv->chan;
	struct litepcie_device *s = chan->litepcie_dev;
	int ret;
	int is_tx, i;
	unsigned int bufs_per_alloc = litepcie_dma_bufs_per_alloc(chan->dma.buf_size);
	size_t alloc_size           = (size_t)chan->dma.buf_size * bufs_per_alloc;
	size_t total_size           = litepcie_dma_total_size(&chan->dma);

	if (vma->vm_end - vma->vm_start != total_size)
		return -EINVAL;

	if (vma->vm_pgoff == 0)
		is_tx = 1;
	else if (vma->vm_pgoff == (total_size >> PAGE_SHIFT))
		is_tx = 0;
	else
		return -EINVAL;

	if (!litepcie_enter(s))
		return -ENODEV;

	/* Map one allocation at a time: buffers are dense in the mapping (buffer n
	 * at n * buf_size), sub-page buffers simply share an allocation. */
	for (i = 0; i < DMA_BUFFER_COUNT; i += bufs_per_alloc) {
		void *cpu_addr;

		if (is_tx)
			cpu_addr = chan->dma.reader_addr[i];
		else
			cpu_addr = chan->dma.writer_addr[i];

		/* Map through the coherent cpu_addr on every architecture: the
		 * dma_addr_t handle is an IOVA when the device sits behind an
		 * IOMMU/SMMU (e.g. PCIe on Jetson Orin), so deriving pages via
		 * phys_to_virt(dma_to_phys(handle)) maps unrelated memory and
		 * zero-copy readers see stale/empty buffers. */
		ret = litepcie_dma_buffer_mmap(&s->dev->dev, vma,
					       vma->vm_start + (size_t)i * chan->dma.buf_size,
					       cpu_addr, alloc_size);
		if (ret) {
			dev_err(&s->dev->dev,
				"mmap remap_pfn_range failed for buffer %d (ret=%d)\n", i, ret);
			litepcie_exit(s);
			return ret;
		}
	}

	litepcie_exit(s);

	return 0;
}

/* Poll for DMA buffer availability */
static unsigned int litepcie_poll(struct file *file, poll_table *wait)
{
	unsigned int mask = 0;

	struct litepcie_chan_priv *chan_priv = file->private_data;
	struct litepcie_chan      *chan      = chan_priv->chan;
	struct litepcie_device    *s         = chan->litepcie_dev;

	if (!litepcie_enter(s))
		return POLLERR | POLLHUP;

	poll_wait(file, &chan->wait_rd, wait);
	poll_wait(file, &chan->wait_wr, wait);

#ifdef DEBUG_POLL
	dev_dbg(&s->dev->dev, "poll: writer hw_count: %10lld / sw_count %10lld\n",
		chan->dma.writer_hw_count, chan->dma.writer_sw_count);
	dev_dbg(&s->dev->dev, "poll: reader hw_count: %10lld / sw_count %10lld\n",
		chan->dma.reader_hw_count, chan->dma.reader_sw_count);
#endif

	/* Report readable as soon as the MSI granularity allows: the historical
	 * 2-buffer hysteresis avoids waking up for a single buffer when one MSI
	 * covers several, but on a channel raising an MSI per buffer it would add
	 * two buffer times of latency to every record. */
	if ((chan->dma.writer_hw_count - chan->dma.writer_sw_count) >
	    min_t(uint32_t, 2, chan->dma.rx_per_irq - 1))
		mask |= POLLIN | POLLRDNORM;

	if ((chan->dma.reader_sw_count - chan->dma.reader_hw_count) < dma_buffer_count/2)
		mask |= POLLOUT | POLLWRNORM;

	litepcie_exit(s);

	return mask;
}

/* IOCTL handling for DMA control and registers */
static long litepcie_ioctl(struct file *file, unsigned int cmd,
			   unsigned long arg)
{
	long ret = 0;

	struct litepcie_chan_priv *chan_priv = file->private_data;
	struct litepcie_chan      *chan      = chan_priv->chan;
	struct litepcie_device    *dev       = chan->litepcie_dev;

	if (!litepcie_enter(dev))
		return -ENODEV;

	switch (cmd) {
	case LITEPCIE_IOCTL_REG:
	{
		struct litepcie_ioctl_reg m;

		if (copy_from_user(&m, (void *)arg, sizeof(m))) {
			ret = -EFAULT;
			break;
		}

		/* m.addr is used unmodified as an offset into the BAR0 mapping, so it
		 * has to be checked against it. Without this the ioctl reads and
		 * writes up to 4 GiB past the end of a 1 MiB mapping, which on a node
		 * the udev rule chmods to 0666 hands every local user an arbitrary
		 * kernel read/write primitive.
		 */
		if ((m.addr & 3) || m.addr < CSR_BASE ||
		    (u64)(m.addr - CSR_BASE) + sizeof(m.val) > dev->bar0_size) {
			ret = -EINVAL;
			break;
		}

		if (m.is_write)
			litepcie_writel(dev, m.addr, m.val);
		else
			m.val = litepcie_readl(dev, m.addr);

		if (copy_to_user((void *)arg, &m, sizeof(m))) {
			ret = -EFAULT;
			break;
		}
	}
	break;
	case LITEPCIE_IOCTL_DMA:
	{
		struct litepcie_ioctl_dma m;

		if (copy_from_user(&m, (void *)arg, sizeof(m))) {
			ret = -EFAULT;
			break;
		}

		/* Loopback control */
		litepcie_writel(chan->litepcie_dev, chan->dma.base + PCIE_DMA_LOOPBACK_ENABLE_OFFSET, m.loopback_enable);
	}
	break;
	case LITEPCIE_IOCTL_DMA_WRITER:
	{
		struct litepcie_ioctl_dma_writer m;

		if (copy_from_user(&m, (void *)arg, sizeof(m))) {
			ret = -EFAULT;
			break;
		}

		if (m.enable != chan->dma.writer_enable) {
			/* Enable / disable DMA */
			if (m.enable) {
				litepcie_dma_writer_start(chan->litepcie_dev, chan->index);
				litepcie_enable_interrupt(chan->litepcie_dev, chan->dma.writer_interrupt);
			} else {
				litepcie_disable_interrupt(chan->litepcie_dev, chan->dma.writer_interrupt);
				litepcie_dma_writer_stop(chan->litepcie_dev, chan->index);
			}
		}

		chan->dma.writer_enable = m.enable;
		litepcie_dma_update_level_stats(&chan->dma);

		m.hw_count = chan->dma.writer_hw_count;
		m.sw_count = chan->dma.writer_sw_count;

		if (copy_to_user((void *)arg, &m, sizeof(m))) {
			ret = -EFAULT;
			break;
		}
	}
	break;
	case LITEPCIE_IOCTL_DMA_READER:
	{
		struct litepcie_ioctl_dma_reader m;

		if (copy_from_user(&m, (void *)arg, sizeof(m))) {
			ret = -EFAULT;
			break;
		}

		if (m.enable != chan->dma.reader_enable) {
			/* Enable / disable DMA */
			if (m.enable) {
				litepcie_dma_reader_start(chan->litepcie_dev, chan->index);
				litepcie_enable_interrupt(chan->litepcie_dev, chan->dma.reader_interrupt);
			} else {
				litepcie_disable_interrupt(chan->litepcie_dev, chan->dma.reader_interrupt);
				litepcie_dma_reader_stop(chan->litepcie_dev, chan->index);
			}
		}

		chan->dma.reader_enable = m.enable;
		litepcie_dma_update_level_stats(&chan->dma);

		m.hw_count = chan->dma.reader_hw_count;
		m.sw_count = chan->dma.reader_sw_count;

		if (copy_to_user((void *)arg, &m, sizeof(m))) {
			ret = -EFAULT;
			break;
		}
	}
	break;
	case LITEPCIE_IOCTL_MMAP_DMA_INFO:
	{
		struct litepcie_ioctl_mmap_dma_info m;

		/* Geometry of *this* channel: each DMA channel has its own chardev, so
		 * a channel configured with a different buffer size reports it here
		 * instead of the compile-time default. The RX window starts right after
		 * the TX window, so dma_rx_buf_offset is also the per-direction mmap
		 * window size userspace maps. */
		m.dma_tx_buf_offset = 0;
		m.dma_tx_buf_size   = chan->dma.buf_size;
		m.dma_tx_buf_count  = dma_buffer_count;

		m.dma_rx_buf_offset = litepcie_dma_total_size(&chan->dma);
		m.dma_rx_buf_size   = chan->dma.buf_size;
		m.dma_rx_buf_count  = dma_buffer_count;

		if (copy_to_user((void *)arg, &m, sizeof(m))) {
			ret = -EFAULT;
			break;
		}
	}
	break;
	case LITEPCIE_IOCTL_MMAP_DMA_WRITER_UPDATE:
	{
		struct litepcie_ioctl_mmap_dma_update m;

		if (copy_from_user(&m, (void *)arg, sizeof(m))) {
			ret = -EFAULT;
			break;
		}

		/* The counters index the buffer ring through a modulo: a negative
		 * value would produce a negative index (C modulo keeps the sign)
		 * and an out-of-bounds buffer access. */
		if (m.sw_count < 0) {
			ret = -EINVAL;
			break;
		}

		chan->dma.writer_sw_count = m.sw_count;
		litepcie_dma_update_level_stats(&chan->dma);
	}
	break;
	case LITEPCIE_IOCTL_MMAP_DMA_READER_UPDATE:
	{
		struct litepcie_ioctl_mmap_dma_update m;

		if (copy_from_user(&m, (void *)arg, sizeof(m))) {
			ret = -EFAULT;
			break;
		}

		if (m.sw_count < 0) {
			ret = -EINVAL;
			break;
		}

		chan->dma.reader_sw_count = m.sw_count;
		litepcie_dma_update_level_stats(&chan->dma);
	}
	break;
	case LITEPCIE_IOCTL_CHAN_INFO:
	{
		struct litepcie_ioctl_chan_info m;

		memset(&m, 0, sizeof(m));
		m.index    = chan->index;
		m.channels = dev->channels;
		if (copy_to_user((void *)arg, &m, sizeof(m)))
			ret = -EFAULT;
	}
	break;
	case LITEPCIE_IOCTL_DMA_STATS:
	{
		struct litepcie_ioctl_dma_stats m;

		if (copy_from_user(&m, (void *)arg, sizeof(m))) {
			ret = -EFAULT;
			break;
		}

		ret = litepcie_dma_fill_stats(chan, &m);
		if (ret)
			break;

		if (copy_to_user((void *)arg, &m, sizeof(m))) {
			ret = -EFAULT;
			break;
		}
	}
	break;
	case LITEPCIE_IOCTL_SATA_DMA:
	{
		struct litepcie_ioctl_sata_dma m;

		if (copy_from_user(&m, (void *)arg, sizeof(m))) {
			ret = -EFAULT;
			break;
		}

		ret = litepcie_ioctl_sata_dma(chan, &m);
		if (copy_to_user((void *)arg, &m, sizeof(m))) {
			ret = -EFAULT;
			break;
		}
	}
	break;
	case LITEPCIE_IOCTL_LOCK:
	{
		struct litepcie_ioctl_lock m;

		if (copy_from_user(&m, (void *)arg, sizeof(m))) {
			ret = -EFAULT;
			break;
		}

		/* Serialize the check-and-set so two processes cannot both win
		 * the same DMA lock, and only release locks this file holds. */
		spin_lock(&chan->litepcie_dev->lock);
		m.dma_reader_status = 1;
		if (m.dma_reader_request) {
			if (chan->dma.reader_lock) {
				m.dma_reader_status = 0;
			} else {
				chan->dma.reader_lock = 1;
				chan_priv->reader = 1;
			}
		}
		if (m.dma_reader_release && chan_priv->reader) {
			chan->dma.reader_lock = 0;
			chan_priv->reader = 0;
		}

		m.dma_writer_status = 1;
		if (m.dma_writer_request) {
			if (chan->dma.writer_lock) {
				m.dma_writer_status = 0;
			} else {
				chan->dma.writer_lock = 1;
				chan_priv->writer = 1;
			}
		}
		if (m.dma_writer_release && chan_priv->writer) {
			chan->dma.writer_lock = 0;
			chan_priv->writer = 0;
		}
		spin_unlock(&chan->litepcie_dev->lock);

		if (copy_to_user((void *)arg, &m, sizeof(m))) {
			ret = -EFAULT;
			break;
		}
	}
	break;
	default:
		ret = -ENOIOCTLCMD;
		break;
	}

	litepcie_exit(dev);

	return ret;
}

static const struct file_operations litepcie_fops = {
	.owner          = THIS_MODULE,
	.unlocked_ioctl = litepcie_ioctl,
	.open           = litepcie_open,
	.release        = litepcie_release,
	.read           = litepcie_read,
	.poll           = litepcie_poll,
	.write          = litepcie_write,
	.mmap           = litepcie_mmap,
};

/* ----------------------------------------------------------------------------------------------- */
/*                                    Device Management                                            */
/* ----------------------------------------------------------------------------------------------- */

/* Reserve this device's minor range. Kept separate from litepcie_alloc_chdev()
 * so that the chardevs can be created at the end of probe.
 */
static int litepcie_reserve_minors(struct litepcie_device *s)
{
	int id = ida_alloc_max(&litepcie_ida,
			       LITEPCIE_MINOR_COUNT / s->channels - 1, GFP_KERNEL);

	if (id < 0)
		return id;

	s->minor_idx  = id;
	s->minor_base = MINOR(litepcie_dev_t) + id * s->channels;

	return 0;
}

static void litepcie_release_minors(struct litepcie_device *s)
{
	ida_free(&litepcie_ida, s->minor_idx);
}

/* Allocate character devices for DMA channels */
static int litepcie_alloc_chdev(struct litepcie_device *s)
{
	int i, j, ret;

	for (i = 0; i < s->channels; i++) {
		struct litepcie_chan *chan = &s->chan[i];

		chan->minor = s->minor_base + i;
		dev_info(&s->dev->dev, "Creating /dev/m2sdr%d\n", chan->minor);

		device_initialize(&chan->device);
		chan->device.devt    = MKDEV(litepcie_major, chan->minor);
		chan->device.class   = litepcie_class;
		chan->device.parent  = &s->dev->dev;
		chan->device.release = litepcie_chan_device_release;

		/* The reference this chardev holds on the device struct. Taken before
		 * anything can call put_device(), dropped by the release() above.
		 */
		kref_get(&s->ref);

		ret = dev_set_name(&chan->device, "m2sdr%d", chan->minor);
		if (ret)
			goto fail;

		cdev_init(&chan->cdev, &litepcie_fops);
		chan->cdev.owner = THIS_MODULE;

		ret = cdev_device_add(&chan->cdev, &chan->device);
		if (ret) {
			dev_err(&s->dev->dev, "Failed to add chardev m2sdr%d\n", chan->minor);
			goto fail;
		}
	}

	return 0;

fail:
	put_device(&s->chan[i].device);
	for (j = 0; j < i; j++) {
		cdev_device_del(&s->chan[j].cdev, &s->chan[j].device);
		put_device(&s->chan[j].device);
	}
	return ret;
}

/* Stop handing the device out. After this returns no new open() reaches the
 * driver, but file descriptors that are already open still exist.
 */
static void litepcie_revoke_chdevs(struct litepcie_device *s)
{
	int i;

	for (i = 0; i < s->channels; i++)
		cdev_device_del(&s->chan[i].cdev, &s->chan[i].device);
}

/* Drop the chardevs' references. If a file descriptor is still open its
 * reference on the cdev holds the struct device alive, so the release() -- and
 * the kfree() behind it -- simply happens when that descriptor is closed.
 */
static void litepcie_release_chdevs(struct litepcie_device *s)
{
	int i;

	for (i = 0; i < s->channels; i++)
		put_device(&s->chan[i].device);
}

/* -----------------------------------------------------------------------------------------------*/
/*                                       PTP/PTM                                                  */
/* -----------------------------------------------------------------------------------------------*/

/* Default nominal time increment (Q8.24 ns/tick, 10 ns: the M2SDR 100 MHz time clock), for the
 * gateware without the time_inc_nominal register. Used at probe with or without PTM. */
#define TIME_CONTROL_INC_NOMINAL  0x0A000000U

#ifdef CSR_PTM_REQUESTER_BASE

/* Time Control Register Addresses */
/* Write Time Low and High Addresses */
#define TIME_CONTROL_WRITE_TIME_L (CSR_TIME_GEN_WRITE_TIME_ADDR + (4))
#define TIME_CONTROL_WRITE_TIME_H (CSR_TIME_GEN_WRITE_TIME_ADDR + (0))

/* Read Time Low and High Addresses */
#define TIME_CONTROL_READ_TIME_L  (CSR_TIME_GEN_READ_TIME_ADDR + (4))
#define TIME_CONTROL_READ_TIME_H  (CSR_TIME_GEN_READ_TIME_ADDR + (0))

/* Time Control Register Flags */
#define TIME_CONTROL_ENABLE       (1 << CSR_TIME_GEN_CONTROL_ENABLE_OFFSET)
#define TIME_CONTROL_READ         (1 << CSR_TIME_GEN_CONTROL_READ_OFFSET)
#define TIME_CONTROL_WRITE        (1 << CSR_TIME_GEN_CONTROL_WRITE_OFFSET)
#define TIME_CONTROL_SYNC_ENABLE  (1 << CSR_TIME_GEN_CONTROL_SYNC_ENABLE_OFFSET)

/* PTM Offset in Nanoseconds (Adjust based on calibration) */
static s64 ptm_offset_ns = -500;

#ifdef CSR_PTP_DISCIPLINE_STATUS_ADDR
#if defined(CSR_CAPABILITY_FEATURES_ADDR) && \
    defined(CSR_CAPABILITY_FEATURES_ETH_PTP_OFFSET) && \
    defined(CSR_CAPABILITY_FEATURES_ETH_PTP_SIZE)
static bool litepcie_has_eth_ptp(struct litepcie_device *dev)
{
	u32 features = litepcie_readl(dev, CSR_CAPABILITY_FEATURES_ADDR);

	return ((features >> CSR_CAPABILITY_FEATURES_ETH_PTP_OFFSET) &
		((1U << CSR_CAPABILITY_FEATURES_ETH_PTP_SIZE) - 1U)) != 0;
}
#else
static bool litepcie_has_eth_ptp(struct litepcie_device *dev)
{
	(void)dev;
	return false;
}
#endif

static bool litepcie_time_owned_by_eth_ptp(struct litepcie_device *dev)
{
	u32 status;

	if (!litepcie_has_eth_ptp(dev))
		return false;

	status = litepcie_readl(dev, CSR_PTP_DISCIPLINE_STATUS_ADDR);
	return ((status >> CSR_PTP_DISCIPLINE_STATUS_ACTIVE_OFFSET) &
		((1U << CSR_PTP_DISCIPLINE_STATUS_ACTIVE_SIZE) - 1U)) != 0;
}
#else
static bool litepcie_time_owned_by_eth_ptp(struct litepcie_device *dev)
{
	(void)dev;
	return false;
}
#endif

static int param_set_s64(const char *val, const struct kernel_param *kp)
{
	s64 tmp;
	int ret = kstrtos64(val, 0, &tmp);

	if (ret)
		return ret;

	*(s64 *)kp->arg = tmp;
	return 0;
}

static int param_get_s64(char *buffer, const struct kernel_param *kp)
{
	return scnprintf(buffer, PAGE_SIZE, "%lld\n", (long long)*(s64 *)kp->arg);
}

static const struct kernel_param_ops param_ops_s64 = {
	.set = param_set_s64,
	.get = param_get_s64,
};

module_param_cb(ptm_offset_ns, &param_ops_s64, &ptm_offset_ns, 0644);
MODULE_PARM_DESC(ptm_offset_ns, "PTM offset in nanoseconds applied to time read/write");

/* PTM Control Register Flags */
#define PTM_CONTROL_ENABLE  (1 << CSR_PTM_REQUESTER_CONTROL_ENABLE_OFFSET)
#define PTM_CONTROL_TRIGGER (1 << CSR_PTM_REQUESTER_CONTROL_TRIGGER_OFFSET)

/* PTM Status Register Flags */
#define PTM_STATUS_VALID    (1 << CSR_PTM_REQUESTER_STATUS_VALID_OFFSET)
#define PTM_STATUS_BUSY     (1 << CSR_PTM_REQUESTER_STATUS_BUSY_OFFSET)

/* PTM Time Registers */
/* T1 Time Low and High (Local Request Timestamp at Requester) */
#define PTM_T1_TIME_L       (CSR_PTM_REQUESTER_T1_TIME_ADDR + (4))
#define PTM_T1_TIME_H       (CSR_PTM_REQUESTER_T1_TIME_ADDR + (0))

/* T2 Time Low and High (Master Response Timestamp at Responder) */
#define PTM_MASTER_TIME_L   (CSR_PTM_REQUESTER_MASTER_TIME_ADDR + (4))
#define PTM_MASTER_TIME_H   (CSR_PTM_REQUESTER_MASTER_TIME_ADDR + (0))

/* T4 Time Low and High (Local Response Receipt Timestamp at Requester) */
#define PTM_T4_TIME_L       (CSR_PTM_REQUESTER_T4_TIME_ADDR + (4))
#define PTM_T4_TIME_H       (CSR_PTM_REQUESTER_T4_TIME_ADDR + (0))

/* Read a 64-bit value from two 32-bit registers */
static u64 litepcie_read64(struct litepcie_device *dev, uint32_t addr)
{
	/* Read the high and low 32-bit parts and combine them */
	return (((u64) litepcie_readl(dev, addr) << 32) |
		(litepcie_readl(dev, addr + 4) & 0xffffffff));
}

/* Read the current time from the device's time generator */
static int litepcie_read_time(struct litepcie_device *dev, struct timespec64 *ts)
{
	struct timespec64 rd_ts;
	s64 value;

	/* Issue a read command to the time generator */
	litepcie_writel(dev, CSR_TIME_GEN_CONTROL_ADDR,
			(TIME_CONTROL_ENABLE | TIME_CONTROL_READ | TIME_CONTROL_SYNC_ENABLE));

	/* Read the high and low parts of the time value */
	value = (((s64) litepcie_readl(dev, TIME_CONTROL_READ_TIME_H) << 32) |
		(litepcie_readl(dev, TIME_CONTROL_READ_TIME_L) & 0xffffffff));

	/* Adjust the value by subtracting PTM offset */
	value = value - ptm_offset_ns;

	/* Convert the value to timespec64 format */
	rd_ts = ns_to_timespec64(value);
	ts->tv_nsec = rd_ts.tv_nsec;
	ts->tv_sec = rd_ts.tv_sec;

	return 0;
}

/* Write a new time to the device's time generator */
static int litepcie_write_time(struct litepcie_device *dev, const struct timespec64 *ts)
{
	s64 value = timespec64_to_ns(ts);

	/* Adjust the value by adding PTM offset */
	value = value + ptm_offset_ns;

	/* Write the low and high parts of the time value */
	litepcie_writel(dev, TIME_CONTROL_WRITE_TIME_L, (value >>  0) & 0xffffffff);
	litepcie_writel(dev, TIME_CONTROL_WRITE_TIME_H, (value >> 32) & 0xffffffff);

	/* Issue a write command to the time generator */
	litepcie_writel(dev, CSR_TIME_GEN_CONTROL_ADDR,
			(TIME_CONTROL_ENABLE | TIME_CONTROL_WRITE | TIME_CONTROL_SYNC_ENABLE));

	return 0;
}

/* PTP clock operation: Get the current time with timestamping */
static int litepcie_ptp_gettimex64(struct ptp_clock_info *ptp,
				   struct timespec64 *ts,
				   struct ptp_system_timestamp *sts)
{
	struct litepcie_device *dev = container_of(ptp, struct litepcie_device,
							   ptp_caps);
	unsigned long flags;

	/* The PTP core calls in outside the file-operation gate; do not touch CSRs
	 * while the link is offline (AER recovery or surprise removal). */
	if (pci_channel_offline(dev->dev))
		return -EIO;

	/* Acquire lock to ensure consistent time reading */
	spin_lock_irqsave(&dev->tmreg_lock, flags);

	/* Capture system timestamps before and after reading device time */
	ptp_read_system_prets(sts);
	litepcie_read_time(dev, ts);
	ptp_read_system_postts(sts);

	/* Release lock */
	spin_unlock_irqrestore(&dev->tmreg_lock, flags);

	return 0;
}

/* PTP clock operation: Set the device time */
static int litepcie_ptp_settime(struct ptp_clock_info *ptp, const struct timespec64 *ts)
{
	struct litepcie_device *dev = container_of(ptp, struct litepcie_device,
							   ptp_caps);
	unsigned long flags;

	/* The PTP core calls in outside the file-operation gate; do not touch CSRs
	 * while the link is offline (AER recovery or surprise removal). */
	if (pci_channel_offline(dev->dev))
		return -EIO;

	/* Acquire lock to prevent concurrent access */
	spin_lock_irqsave(&dev->tmreg_lock, flags);

	if (litepcie_time_owned_by_eth_ptp(dev)) {
		spin_unlock_irqrestore(&dev->tmreg_lock, flags);
		return -EBUSY;
	}

	/* Write the new time to the device */
	litepcie_write_time(dev, ts);

	/* Release lock */
	spin_unlock_irqrestore(&dev->tmreg_lock, flags);

	return 0;
}

/* PTP clock operation: Adjust the frequency by scaled parts per million */
static int litepcie_ptp_adjfine(struct ptp_clock_info *ptp, long scaled_ppm)
{
	struct litepcie_device *dev = container_of(ptp, struct litepcie_device,
							   ptp_caps);
	unsigned long flags;

	/* The PTP core calls in outside the file-operation gate; do not touch CSRs
	 * while the link is offline (AER recovery or surprise removal). */
	if (pci_channel_offline(dev->dev))
		return -EIO;

	/* Acquire lock to prevent concurrent access */
	spin_lock_irqsave(&dev->tmreg_lock, flags);

	/* Convert scaled_ppm (Q16.16) to signed ppb */
	int64_t ppb = (scaled_ppm * 1000LL) >> 16; /* *1000 / 65536 */

	if (litepcie_time_owned_by_eth_ptp(dev)) {
		spin_unlock_irqrestore(&dev->tmreg_lock, flags);
		return -EBUSY;
	}

	/* Nominal step of the time domain (10 ns << 24 for the 100MHz SI5351-backed one on M2SDR). */
	uint32_t add_nom = dev->time_inc_nominal;

	/* Compute add_new = add_nom * (1 + ppb / 1e9) */
	uint64_t add_new = div64_u64((uint64_t)add_nom * (1000000000LL + ppb), 1000000000LL);

	/* Update Step with add_new */
	litepcie_writel(dev, CSR_TIME_GEN_TIME_INC_ADDR, (uint32_t) add_new);

	/* Release lock */
	spin_unlock_irqrestore(&dev->tmreg_lock, flags);

	return 0;
}

/* PTP clock operation: Adjust the time by a given delta in nanoseconds */
static int litepcie_ptp_adjtime(struct ptp_clock_info *ptp, s64 delta)
{
	struct litepcie_device *dev = container_of(ptp, struct litepcie_device,
							   ptp_caps);
	struct timespec64 now, then = ns_to_timespec64(delta);
	unsigned long flags;

	/* The PTP core calls in outside the file-operation gate; do not touch CSRs
	 * while the link is offline (AER recovery or surprise removal). */
	if (pci_channel_offline(dev->dev))
		return -EIO;

	/* Acquire lock to prevent concurrent access */
	spin_lock_irqsave(&dev->tmreg_lock, flags);

	if (litepcie_time_owned_by_eth_ptp(dev)) {
		spin_unlock_irqrestore(&dev->tmreg_lock, flags);
		return -EBUSY;
	}

	/* Read current time, add delta, and write back */
	litepcie_read_time(dev, &now);
	now = timespec64_add(now, then);
	litepcie_write_time(dev, &now);

	/* Release lock */
	spin_unlock_irqrestore(&dev->tmreg_lock, flags);
	return 0;
}

/* Obtain a synchronized device and system timestamp */
static int litepcie_phc_get_syncdevicetime(ktime_t *device,
						  struct system_counterval_t *system,
						  void *ctx)
{
	u32 t1_curr_h, t1_curr_l;
	u32 t2_curr_h, t2_curr_l;
	u32 prop_delay;
	u32 reg;
	u64 ptm_master_time;
	struct litepcie_device *dev = ctx;
	u64 t1_curr;
	ktime_t t1, t2_curr;
	int count = 100;

	/* The PTP core calls in outside the file-operation gate; do not touch CSRs
	 * while the link is offline (AER recovery or surprise removal). */
	if (pci_channel_offline(dev->dev))
		return -EIO;

	/* Get a snapshot of system clocks to use as historic value */
	ktime_get_snapshot(&dev->snapshot);

	/* Trigger a PTM request */
	litepcie_writel(dev, CSR_PTM_REQUESTER_CONTROL_ADDR,
		PTM_CONTROL_ENABLE | PTM_CONTROL_TRIGGER);

	/* Wait until PTM request is complete */
	do {
		reg = litepcie_readl(dev, CSR_PTM_REQUESTER_STATUS_ADDR);
		if ((reg & PTM_STATUS_BUSY) == 0)
			break;
	} while (--count);

	if (!count) {
		printk("Exceeded number of tries for PTM cycle\n");
		return -ETIMEDOUT;
	}

	/* Read T1 time (Local Request Timestamp at Requester) */
	t1_curr_l = litepcie_readl(dev, PTM_T1_TIME_L);
	t1_curr_h = litepcie_readl(dev, PTM_T1_TIME_H);
	t1_curr   = ((u64)t1_curr_h << 32 | t1_curr_l);
	t1        = ns_to_ktime(t1_curr);

	/* Read T2 time (Master Response Timestamp at Responder) */
	t2_curr_l = litepcie_readl(dev, PTM_MASTER_TIME_L);
	t2_curr_h = litepcie_readl(dev, PTM_MASTER_TIME_H);
	t2_curr   = ((u64)t2_curr_h << 32 | t2_curr_l);

	/* Read propagation delay (t3 - t2 from downstream port) */
	prop_delay = litepcie_readl(dev, CSR_PTM_REQUESTER_LINK_DELAY_ADDR);

	/* Compute PTM Master Time */
	ptm_master_time = t2_curr - (((dev->t4_prev - dev->t1_prev) - prop_delay) >> 1);

	/* Set device time */
	*device = t1;

#if IS_ENABLED(CONFIG_X86_TSC) && !defined(CONFIG_UML)
	/* Convert ART to TSC */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 12, 0)
	*system = convert_art_ns_to_tsc(ptm_master_time);
#else
	system->cycles = ptm_master_time;
	system->cs_id = CSID_X86_ART;
#endif
#else
	*system = (struct system_counterval_t) { };
#endif

	/* Store T4 and T1 for next request */
	dev->t4_prev = litepcie_read64(dev, CSR_PTM_REQUESTER_T4_TIME_ADDR);
	dev->t1_prev = t1_curr;

	return 0;
}

/* PTP clock operation: Get cross timestamp between system and device clocks */
static int litepcie_ptp_getcrosststamp(struct ptp_clock_info *ptp,
					  struct system_device_crosststamp *cts)
{
	struct litepcie_device *dev = container_of(ptp, struct litepcie_device,
							   ptp_caps);

	/* Obtain the cross timestamp using the provided helper */
	return get_device_system_crosststamp(litepcie_phc_get_syncdevicetime,
						 dev, &dev->snapshot, cts);
}

/* PTP clock operation: Enable or disable features (not supported) */
static int litepcie_ptp_enable(struct ptp_clock_info __always_unused *ptp,
				 struct ptp_clock_request __always_unused *request,
				 int __always_unused on)
{
	return -EOPNOTSUPP;
}

/* PTP clock capabilities and function pointers */
static struct ptp_clock_info litepcie_ptp_info = {
	.owner          = THIS_MODULE,
	.name           = LITEPCIE_NAME,
	.max_adj        = 1000000000,
	.n_alarm        = 0,
	.n_ext_ts       = 0,
	.n_per_out      = 0,
	.n_pins         = 0,
	.pps            = 0,
	.gettimex64     = litepcie_ptp_gettimex64,
	.settime64      = litepcie_ptp_settime,
	.adjtime        = litepcie_ptp_adjtime,
	.adjfine        = litepcie_ptp_adjfine,
	.getcrosststamp = litepcie_ptp_getcrosststamp,
	.enable         = litepcie_ptp_enable,
};
#endif

/* -----------------------------------------------------------------------------------------------*/
/*                                 Probe / Remove / Module                                        */
/* -----------------------------------------------------------------------------------------------*/

/* Probe the LitePCIe PCI device */
static int litepcie_pci_probe(struct pci_dev *dev, const struct pci_device_id *id)
{
	int ret  = 0;
	int irqs = 0;
	uint8_t rev_id;
	int i;
	char fpga_identifier[256];
	struct litepcie_device *litepcie_dev = NULL;
#ifdef CSR_UART_XOVER_RXTX_ADDR
	struct resource *tty_res = NULL;
#endif
#ifdef CSR_PTM_REQUESTER_BASE
	int count = 100;
#endif

	dev_info(&dev->dev, "\e[1m[Probing device]\e[0m\n");

	/* Allocate memory for the LitePCIe device structure */
	/* Not devm: this allocation holds the chardevs and has to outlive an
	 * unbind that happens while a file descriptor is still open. It is freed
	 * by the last kref_put().
	 */
	litepcie_dev = kzalloc(sizeof(struct litepcie_device), GFP_KERNEL);
	if (!litepcie_dev)
		return -ENOMEM;

	kref_init(&litepcie_dev->ref);
	init_rwsem(&litepcie_dev->hw_lock);

	pci_set_drvdata(dev, litepcie_dev);
	litepcie_dev->dev = dev;
	spin_lock_init(&litepcie_dev->lock);
	mutex_init(&litepcie_dev->sata_dma_lock);

	/* Enable the PCI device */
	ret = pcim_enable_device(dev);
	if (ret != 0) {
		dev_err(&dev->dev, "Cannot enable device\n");
		goto fail1;
	}

	/* Keep the device from bus-mastering until the core is reset and its DMA
	 * buffers are (re)mapped: a device left bus-mastering by an unclean teardown
	 * would otherwise DMA to stale addresses and fault the IOMMU before we are
	 * ready. Bus mastering is enabled below, after litepcie_dma_init(). */
	pci_clear_master(dev);

	ret = -EIO;

	/* Check the device version */
	pci_read_config_byte(dev, PCI_REVISION_ID, &rev_id);
	if (rev_id != 0) {
		dev_err(&dev->dev, "Unsupported device version %d\n", rev_id);
		goto fail1;
	}

	/* Check the BAR0 configuration */
	if (!(pci_resource_flags(dev, 0) & IORESOURCE_MEM)) {
		dev_err(&dev->dev, "Invalid BAR0 configuration\n");
		goto fail1;
	}

	/* Request and map BAR0 */
	if (pcim_iomap_regions(dev, BIT(0), LITEPCIE_NAME) < 0) {
		dev_err(&dev->dev, "Could not request regions\n");
		goto fail1;
	}

	litepcie_dev->bar0_size = pci_resource_len(dev, 0);
	litepcie_dev->bar0_addr = pcim_iomap_table(dev)[0];
	if (!litepcie_dev->bar0_addr) {
		dev_err(&dev->dev, "Could not map BAR0\n");
		goto fail1;
	}

	/* Start from a quiet core: no interrupt source enabled. The DMA engines are stopped
	 * below, once their registers are known and before the board may master the bus. */
	litepcie_writel(litepcie_dev, CSR_PCIE_MSI_ENABLE_ADDR, 0);

#ifdef CSR_CTRL_RESET_ADDR
	if (reset_at_probe) {
		litepcie_writel(litepcie_dev, CSR_CTRL_RESET_ADDR, 1);
		msleep(10);

		/* The core does not always answer 10 ms after its reset (the PLL locks again):
		 * wait for the first word of the identifier, 1 s at most. */
		for (i = 0; i < 20; i++) {
			if (litepcie_readl(litepcie_dev, CSR_IDENTIFIER_MEM_BASE) != 0xffffffff)
				break;
			msleep(50);
		}
		if (i)
			dev_info(&dev->dev, "Core ready after %d more read(s) of the identifier\n", i);
	}
#endif

	/* Read and display the FPGA identifier.
	 *
	 * Bail out on the first all-ones word: an unreachable core reads back
	 * 0xffffffff on every access and each of those reads costs a full PCIe
	 * completion timeout (up to 50 ms). Blindly reading the whole 256-word
	 * region then stalls the machine for the best part of a minute before
	 * logging a "Version \xff\xff..." string and continuing into a probe that
	 * cannot work anyway. */
	for (i = 0; i < (int)sizeof(fpga_identifier) - 1; i++) {
		uint32_t word = litepcie_readl(litepcie_dev, CSR_IDENTIFIER_MEM_BASE + i * 4);

		if (word == 0xffffffff) {
			dev_err(&dev->dev,
				"BAR0 reads all-ones at identifier word %d: link down or core unresponsive\n",
				i);
			ret = -EIO;
			goto fail1;
		}

		fpga_identifier[i] = word;
		if (!fpga_identifier[i])
			break;
	}
	fpga_identifier[sizeof(fpga_identifier) - 1] = '\0';
	dev_info(&dev->dev, "Version %s\n", fpga_identifier);

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 18, 0)
	ret = pci_set_dma_mask(dev, DMA_BIT_MASK(DMA_ADDR_WIDTH));
#else
	ret = dma_set_mask(&dev->dev, DMA_BIT_MASK(DMA_ADDR_WIDTH));
#endif
	if (ret) {
		dev_err(&dev->dev, "Failed to set DMA mask\n");
		goto fail1;
	}

	/* Allocate IRQs (MSI or MSI-X) */
#ifdef CSR_PCIE_MSI_PBA_ADDR
	/* MSI-X */
	irqs = pci_alloc_irq_vectors(dev, 1, 32, PCI_IRQ_MSIX);
#else
	/* MSI Single / MultiVector */
	irqs = pci_alloc_irq_vectors(dev, 1, 32, PCI_IRQ_MSI);
#endif
	if (irqs < 0) {
		dev_err(&dev->dev, "Failed to enable MSI\n");
		ret = irqs;
		goto fail1;
	}
#ifdef CSR_PCIE_MSI_PBA_ADDR
	dev_info(&dev->dev, "%d MSI-X IRQs allocated.\n", irqs);
#else
	dev_info(&dev->dev, "%d MSI IRQs allocated.\n", irqs);
#endif

	litepcie_dev->irqs = 0;
	for (i = 0; i < irqs; i++) {
		int irq = pci_irq_vector(dev, i);

		/* Request IRQ */
		ret = request_irq(irq, litepcie_interrupt, 0, LITEPCIE_NAME, litepcie_dev);
		if (ret < 0) {
			dev_err(&dev->dev, "Failed to allocate IRQ %d\n", irq);
			goto fail2;
		}
		litepcie_dev->irqs += 1;
	}

	litepcie_dev->channels = litepcie_dma_channels(litepcie_dev);
	litepcie_dev->sata_irq_base = 2*litepcie_dev->channels;
	if (litepcie_dev->channels != DMA_CHANNELS)
		dev_info(&dev->dev, "%d DMA channels\n", litepcie_dev->channels);

	ret = litepcie_reserve_minors(litepcie_dev);
	if (ret < 0) {
		dev_err(&dev->dev, "Failed to allocate a minor range\n");
		goto fail2;
	}

	for (i = 0; i < litepcie_dev->channels; i++) {
		litepcie_dev->chan[i].index           = i;
		litepcie_dev->chan[i].litepcie_dev    = litepcie_dev;
		litepcie_dev->chan[i].dma.buf_size    = dma_buffer_size[i];
		litepcie_dev->chan[i].dma.rx_per_irq  = litepcie_dma_rx_per_irq(i);
		litepcie_dev->chan[i].dma.tx_per_irq  = litepcie_dma_tx_per_irq(i);
		litepcie_dev->chan[i].dma.writer_lock = 0;
		litepcie_dev->chan[i].dma.reader_lock = 0;
		init_waitqueue_head(&litepcie_dev->chan[i].wait_rd);
		init_waitqueue_head(&litepcie_dev->chan[i].wait_wr);
		litepcie_dev->chan[i].dma.base             = litepcie_dma_base(i);
		litepcie_dev->chan[i].dma.writer_interrupt = LITEPCIE_DMA_WRITER_INTERRUPT(i);
		litepcie_dev->chan[i].dma.reader_interrupt = LITEPCIE_DMA_READER_INTERRUPT(i);
	}

	/* Report the DMA ring geometry of each channel */
	for (i = 0; i < litepcie_dev->channels; i++) {
		struct litepcie_dma_chan *dmachan = &litepcie_dev->chan[i].dma;

		dev_info(&dev->dev, "DMA%d: %d x %u bytes (%zu KiB ring), MSI every %u RX / %u TX buffer(s)\n",
			 i, dma_buffer_count, dmachan->buf_size,
			 (size_t)dma_buffer_count * dmachan->buf_size / 1024, dmachan->rx_per_irq,
			 dmachan->tx_per_irq);
	}

	/* Allocate all DMA buffers */
	ret = litepcie_dma_init(litepcie_dev);
	if (ret) {
		dev_err(&dev->dev, "Failed to allocate DMA\n");
		goto fail2;
	}

	/* Core was reset and DMA buffers are now mapped: it is safe to let the
	 * device bus-master (held off since pcim_enable_device above). */
	litepcie_stop_dma(litepcie_dev);
	pci_set_master(dev);

#ifdef LITEPCIE_HAS_SATA_DMA
	if (litepcie_soc_has_sata(litepcie_dev))
		litepcie_sata_dma_alloc(litepcie_dev);
#endif

	/* LiteUART platform device */
#ifdef CSR_UART_XOVER_RXTX_ADDR
	tty_res = devm_kzalloc(&dev->dev, sizeof(struct resource), GFP_KERNEL);
	if (!tty_res) {
		ret = -ENOMEM;
		goto fail3;
	}
	tty_res->start =
		(resource_size_t) litepcie_dev->bar0_addr +
		CSR_UART_XOVER_RXTX_ADDR - CSR_BASE;
	tty_res->flags = IORESOURCE_REG;
	litepcie_dev->uart = platform_device_register_simple("liteuart", litepcie_dev->minor_idx, tty_res, 1);
	if (IS_ERR(litepcie_dev->uart)) {
		ret = PTR_ERR(litepcie_dev->uart);
		goto fail2;
	}
#endif

	/* Nominal time increment: read from the gateware (depends on the time clock of the board). */
	litepcie_dev->time_inc_nominal = TIME_CONTROL_INC_NOMINAL;
#ifdef CSR_TIME_GEN_TIME_INC_NOMINAL_ADDR
	{
		u32 time_inc_nominal = litepcie_readl(litepcie_dev, CSR_TIME_GEN_TIME_INC_NOMINAL_ADDR);
		/* Older gateware: register absent (reads 0 or all ones), keep the M2SDR default. */
		if ((time_inc_nominal != 0) && (time_inc_nominal != 0xffffffff))
			litepcie_dev->time_inc_nominal = time_inc_nominal;
	}
#endif

	/* PTP setup */
#ifdef CSR_PTM_REQUESTER_BASE
	litepcie_dev->ptp_caps = litepcie_ptp_info;
	litepcie_dev->litepcie_ptp_clock = ptp_clock_register(&litepcie_dev->ptp_caps, &dev->dev);
	if (IS_ERR(litepcie_dev->litepcie_ptp_clock)) {
		ret = PTR_ERR(litepcie_dev->litepcie_ptp_clock);
		goto fail3;
	}

	/* Display created PTP device */
	dev_info(&dev->dev, "PTP clock registered as /dev/ptp%d\n", ptp_clock_index(litepcie_dev->litepcie_ptp_clock));

	/* Enable timer (time) counter */
	litepcie_writel(litepcie_dev, CSR_TIME_GEN_CONTROL_ADDR, TIME_CONTROL_ENABLE | TIME_CONTROL_SYNC_ENABLE);

	/* Enable PTM control and start first request */
	litepcie_writel(litepcie_dev, CSR_PTM_REQUESTER_CONTROL_ADDR, PTM_CONTROL_ENABLE | PTM_CONTROL_TRIGGER);

	/* Prepare T1 & T4 for next request */
	do {
		if ((litepcie_readl(litepcie_dev, CSR_PTM_REQUESTER_STATUS_ADDR) & PTM_STATUS_BUSY) == 0)
			break;
	} while (--count);

	litepcie_writel(litepcie_dev, CSR_PTM_REQUESTER_CONTROL_ADDR, PTM_CONTROL_ENABLE | PTM_CONTROL_TRIGGER);
	count = 100;
	do {
		if ((litepcie_readl(litepcie_dev, CSR_PTM_REQUESTER_STATUS_ADDR) & PTM_STATUS_BUSY) == 0)
			break;
	} while (--count);

	litepcie_dev->t4_prev = litepcie_read64(litepcie_dev, CSR_PTM_REQUESTER_T4_TIME_ADDR);

	litepcie_dev->t1_prev = (((u64)litepcie_readl(litepcie_dev, PTM_T1_TIME_L) << 32) |
		litepcie_readl(litepcie_dev, PTM_T1_TIME_H));

	spin_lock_init(&litepcie_dev->tmreg_lock);
#endif

	/* Create all chardev in /dev. This is the last step of probe: everything
	 * they expose to userspace is initialised above.
	 */
	ret = litepcie_alloc_chdev(litepcie_dev);
	if (ret) {
		dev_err(&dev->dev, "Failed to allocate character device\n");
		goto fail3;
	}

	return 0;

fail3:
#ifdef CSR_PTM_REQUESTER_BASE
	if (!IS_ERR_OR_NULL(litepcie_dev->litepcie_ptp_clock))
		ptp_clock_unregister(litepcie_dev->litepcie_ptp_clock);
#endif
#ifdef CSR_UART_XOVER_RXTX_ADDR
	if (!IS_ERR_OR_NULL(litepcie_dev->uart))
		platform_device_unregister(litepcie_dev->uart);
#endif
fail2:
	/* Release the requested IRQ handlers before dropping the vectors:
	 * pci_free_irq_vectors() on a vector with a live handler hits the
	 * free_msi_irqs() BUG_ON and turns a probe error into an Oops. */
	while (litepcie_dev->irqs > 0) {
		int irq = pci_irq_vector(dev, --litepcie_dev->irqs);

		free_irq(irq, litepcie_dev);
	}
	pci_free_irq_vectors(dev);
	litepcie_release_minors(litepcie_dev);
fail1:
	/* The chardevs were never created, so this drops the last reference. */
	kref_put(&litepcie_dev->ref, litepcie_dev_free);
	return ret;
}

/* Remove the LitePCIe PCI device */
static void litepcie_pci_remove(struct pci_dev *dev)
{
	int i, irq;
	struct litepcie_device *litepcie_dev;

	litepcie_dev = pci_get_drvdata(dev);

	dev_info(&dev->dev, "\e[1m[Removing device]\e[0m\n");

	/* Stop handing the device out first: no new open() gets through here. */
	litepcie_revoke_chdevs(litepcie_dev);

	/* Then close the gate. Taking hw_lock for writing waits for the file
	 * operations already between litepcie_enter() and litepcie_exit() to
	 * finish and keeps new ones out, so the teardown below has the hardware
	 * to itself.
	 */
	down_write(&litepcie_dev->hw_lock);
	litepcie_dev->disconnected = true;
	up_write(&litepcie_dev->hw_lock);

	for (i = 0; i < litepcie_dev->channels; i++) {
		/* read() and write() sleep outside the gate, so wake them up; their
		 * wait conditions test disconnected and they return -ENODEV.
		 */
		wake_up_interruptible(&litepcie_dev->chan[i].wait_rd);
		wake_up_interruptible(&litepcie_dev->chan[i].wait_wr);

		/* Drop userspace mappings of the DMA buffers before devres frees
		 * them, otherwise a process that mmap'd a ring keeps a read/write
		 * window onto pages that go back to the page allocator.
		 */
		if (litepcie_dev->chan[i].mapping)
			unmap_mapping_range(litepcie_dev->chan[i].mapping, 0, 0, 1);
	}

	/* Stop DMA at the PCIe level FIRST: clearing Bus Master Enable in config
	 * space stops the device issuing any new DMA immediately, even if the MMIO
	 * stop below cannot reach a wedged core. Otherwise a still-bus-mastering
	 * FPGA writes into the buffers we are about to free -> IOMMU IO_PAGE_FAULT,
	 * which can escalate (probe soft-lockup, D3cold) to a power-cycle-only wedge.
	 * In-flight transactions complete cleanly; only new ones are blocked. */
	pci_clear_master(dev);

	/* Stop the DMAs */
	litepcie_stop_dma(litepcie_dev);

	/* The interrupt disables below are MMIO: on an offline link each access
	 * burns a completion timeout and changes nothing, so skip straight to
	 * releasing the host-side resources. */
	if (!pci_channel_offline(dev)) {
#ifdef CSR_SATA_PHY_BASE
		if (litepcie_soc_has_sata(litepcie_dev)) {
			/* Disable SATA interrupts */
#ifdef SATA_SECTOR2MEM_INTERRUPT
			litepcie_disable_interrupt(litepcie_dev, LITEPCIE_SATA_SECTOR2MEM_INTERRUPT(litepcie_dev));
#endif
#ifdef SATA_MEM2SECTOR_INTERRUPT
			litepcie_disable_interrupt(litepcie_dev, LITEPCIE_SATA_MEM2SECTOR_INTERRUPT(litepcie_dev));
#endif
		}
#endif

		/* Disable all interrupts */
		litepcie_writel(litepcie_dev, CSR_PCIE_MSI_ENABLE_ADDR, 0);
	}

    /* Unregister PTP */
#ifdef CSR_PTM_REQUESTER_BASE
	if (litepcie_dev->litepcie_ptp_clock) {
		ptp_clock_unregister(litepcie_dev->litepcie_ptp_clock);
		litepcie_dev->litepcie_ptp_clock = NULL;
	}
#endif

	/* Free all IRQs */
	for (i = 0; i < litepcie_dev->irqs; i++) {
		irq = pci_irq_vector(dev, i);
		free_irq(irq, litepcie_dev);
	}

#ifdef CSR_UART_XOVER_RXTX_ADDR
	platform_device_unregister(litepcie_dev->uart);
#endif

	pci_free_irq_vectors(dev);

	/* Release the chardevs last. A file descriptor that is still open keeps
	 * the allocation alive through its reference on the cdev; every file
	 * operation it can still make is refused by the gate above.
	 */
	litepcie_release_chdevs(litepcie_dev);
	litepcie_release_minors(litepcie_dev);
	kref_put(&litepcie_dev->ref, litepcie_dev_free);
}

/* PCI device ID table */
static const struct pci_device_id litepcie_pci_ids[] = {
	{ PCI_DEVICE(PCIE_XILINX_VENDOR_ID, PCIE_XILINX_DEVICE_ID_S7_GEN2_X1), },
	{ PCI_DEVICE(PCIE_XILINX_VENDOR_ID, PCIE_XILINX_DEVICE_ID_S7_GEN2_X2), },
	{ PCI_DEVICE(PCIE_XILINX_VENDOR_ID, PCIE_XILINX_DEVICE_ID_S7_GEN2_X4), },
	{ PCI_DEVICE(PCIE_XILINX_VENDOR_ID, PCIE_XILINX_DEVICE_ID_USP_GEN2_X1), },
	{ PCI_DEVICE(PCIE_XILINX_VENDOR_ID, PCIE_XILINX_DEVICE_ID_USP_GEN2_X2), },
	{ PCI_DEVICE(PCIE_XILINX_VENDOR_ID, PCIE_XILINX_DEVICE_ID_USP_GEN2_X4), },
	{ PCI_DEVICE(PCIE_XILINX_VENDOR_ID, PCIE_XILINX_DEVICE_ID_USP_GEN2_X8), },
	{ PCI_DEVICE(PCIE_XILINX_VENDOR_ID, PCIE_XILINX_DEVICE_ID_USP_GEN2_X16), },
	{ PCI_DEVICE(PCIE_XILINX_VENDOR_ID, PCIE_XILINX_DEVICE_ID_USP_GEN3_X1), },
	{ PCI_DEVICE(PCIE_XILINX_VENDOR_ID, PCIE_XILINX_DEVICE_ID_USP_GEN3_X2), },
	{ PCI_DEVICE(PCIE_XILINX_VENDOR_ID, PCIE_XILINX_DEVICE_ID_USP_GEN3_X4), },
	{ PCI_DEVICE(PCIE_XILINX_VENDOR_ID, PCIE_XILINX_DEVICE_ID_USP_GEN3_X8), },
	{ PCI_DEVICE(PCIE_XILINX_VENDOR_ID, PCIE_XILINX_DEVICE_ID_USP_GEN3_X16), },
	{ PCI_DEVICE(PCIE_XILINX_VENDOR_ID, PCIE_XILINX_DEVICE_ID_USP_GEN4_X1), },
	{ PCI_DEVICE(PCIE_XILINX_VENDOR_ID, PCIE_XILINX_DEVICE_ID_USP_GEN4_X2), },
	{ PCI_DEVICE(PCIE_XILINX_VENDOR_ID, PCIE_XILINX_DEVICE_ID_USP_GEN4_X4), },
	{ PCI_DEVICE(PCIE_XILINX_VENDOR_ID, PCIE_XILINX_DEVICE_ID_USP_GEN4_X8), },
	{ PCI_DEVICE(PCIE_XILINX_VENDOR_ID, PCIE_XILINX_DEVICE_ID_USP_GEN4_X16), },
	{ 0, }
};
MODULE_DEVICE_TABLE(pci, litepcie_pci_ids);

/* PCI driver structure */
/* ----------------------------------------------------------------------------------------------- */
/*                                    PCIe Error Handling                                          */
/* ----------------------------------------------------------------------------------------------- */

/* Called by the PCI core when the port above us reports an error (AER/DPC).
 *
 * Without this callback the kernel gives up on a fatal error with "can't
 * recover (no error_detected callback)" and the whole machine is typically
 * rebooted to get the board back. The policy here is deliberately to fail
 * fast rather than attempt an in-place recovery: on the events observed so
 * far (#156), a slot reset does not restore BAR0 access, and even a
 * remove + rescan restores MMIO but not endpoint-initiated DMA - only a full
 * FPGA re-initialization does. So the handler fences the device off (the PCI
 * core has already marked the channel offline, which litepcie_dev_gone()
 * reports to every file operation), wakes the DMA waiters so they return
 * instead of sleeping on counters that can never advance, and asks the core
 * to disconnect. The device then detaches through the normal remove path -
 * fast, since the offline guards skip the doomed MMIO - and comes back with
 * a rescan once the board has been re-initialized. */
static pci_ers_result_t litepcie_pci_error_detected(struct pci_dev *dev,
						    pci_channel_state_t state)
{
	struct litepcie_device *litepcie_dev = pci_get_drvdata(dev);
	int i;

	dev_err(&dev->dev, "PCIe error detected (channel state %u)\n", (unsigned int)state);

	if (state == pci_channel_io_normal) {
		/* Non-fatal: the link still works, nothing to tear down. */
		return PCI_ERS_RESULT_CAN_RECOVER;
	}

	/* read()/write() sleep outside the gate; their wait conditions test
	 * litepcie_dev_gone(), which reports the offline channel state the PCI
	 * core set before calling us. */
	if (litepcie_dev) {
		for (i = 0; i < litepcie_dev->channels; i++) {
			wake_up_interruptible(&litepcie_dev->chan[i].wait_rd);
			wake_up_interruptible(&litepcie_dev->chan[i].wait_wr);
		}
	}

	return PCI_ERS_RESULT_DISCONNECT;
}

static const struct pci_error_handlers litepcie_pci_err_handlers = {
	.error_detected = litepcie_pci_error_detected,
};

static struct pci_driver litepcie_pci_driver = {
	.name        = LITEPCIE_NAME,
	.id_table    = litepcie_pci_ids,
	.probe       = litepcie_pci_probe,
	.remove      = litepcie_pci_remove,
	.err_handler = &litepcie_pci_err_handlers,
};

/* Module initialization function */
static int __init litepcie_module_init(void)
{
	int ret;
	int res;

	/* Check the DMA ring geometry parameters before touching anything else */
	ret = litepcie_dma_check_params();
	if (ret)
		return ret;

	res = liteuart_init();
	if (res)
		return res;

	#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 4, 0)
		litepcie_class = class_create(THIS_MODULE, LITEPCIE_NAME);
	#else
		litepcie_class = class_create(LITEPCIE_NAME);
	#endif
	if (!litepcie_class) {
		ret = -EEXIST;
		pr_err(" Failed to create class\n");
		goto fail_create_class;
	}

	ret = alloc_chrdev_region(&litepcie_dev_t, 0, LITEPCIE_MINOR_COUNT, LITEPCIE_NAME);
	if (ret < 0) {
		pr_err("Could not allocate char device\n");
		goto fail_alloc_chrdev_region;
	}
	litepcie_major = MAJOR(litepcie_dev_t);

	ret = pci_register_driver(&litepcie_pci_driver);
	if (ret < 0) {
		pr_err("Error while registering PCI driver\n");
		goto fail_register;
	}

	return 0;

fail_register:
	unregister_chrdev_region(litepcie_dev_t, LITEPCIE_MINOR_COUNT);
fail_alloc_chrdev_region:
	class_destroy(litepcie_class);
fail_create_class:
	return ret;
}

/* Module exit function */
static void __exit litepcie_module_exit(void)
{
	pci_unregister_driver(&litepcie_pci_driver);
	unregister_chrdev_region(litepcie_dev_t, LITEPCIE_MINOR_COUNT);
	ida_destroy(&litepcie_ida);
	class_destroy(litepcie_class);

	liteuart_exit();
}

module_init(litepcie_module_init);
module_exit(litepcie_module_exit);

MODULE_LICENSE("GPL");
