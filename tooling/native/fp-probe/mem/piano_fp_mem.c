// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Leo Zhang.
/*
 * Shared memory for QTEE that is large and below 4 GB, for one process (owner=PID) and while this module is loaded.
 *
 * gfpia needs both: its image is 11.7 MB, and the driver's own pool (qcomtee/shm.c) ends at the page allocator's 4 MB; and its
 * messages carry a 32-bit address, while that pool takes memory anywhere. Stock takes both from its QSEECom heaps.
 *
 * The pool of the QTEE device is an operations table. This module puts its own table there, which serves only what OWNER allocates to
 * share as a memory object (never the driver's private message buffers) and passes everything else to the original. The memory comes
 * from the kernel's contiguous area (32 MB, which the display may use too) through a device with a 32-bit DMA mask, or else from
 * ordinary memory below 4 GB. It gets a SHM bridge as the driver's own does, and is cleared before it goes back. Every such piece
 * holds this module, so it cannot be unloaded under one.
 */
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/gfp.h>
#include <linux/firmware/qcom/qcom_tzmem.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/sched.h>
#include <linux/tee_core.h>
#include <linux/tee_drv.h>

static int owner;
module_param(owner, int, 0444);

#define PIECES 32
#define LIMIT SZ_16M   /* of one piece */

static struct piece {
	struct tee_shm *shm;
	struct page *page;
	dma_addr_t dma;
	bool ordinary;
} pieces[PIECES];
static DEFINE_MUTEX(lock);
static struct platform_device *device;
static struct tee_context *context;   /* keeps the QTEE driver and its pool */
static struct tee_shm_pool *pool;
static const struct tee_shm_pool_ops *original;

static struct piece *find(const struct tee_shm *shm)
{
	for (int i = 0; i < PIECES; i++)
		if (pieces[i].shm == shm)
			return &pieces[i];
	return NULL;
}

static bool take(struct piece *piece, size_t size)
{
	piece->page = dma_alloc_pages(&device->dev, size, &piece->dma, DMA_BIDIRECTIONAL, GFP_KERNEL | __GFP_NOWARN);
	piece->ordinary = !piece->page;
	if (piece->ordinary) {
		piece->page = alloc_contig_pages(size >> PAGE_SHIFT, GFP_KERNEL | GFP_DMA32 | __GFP_NOWARN, numa_mem_id(), NULL);
		if (piece->page)
			memset(page_address(piece->page), 0, size);
	}
	return piece->page;
}

static void give(struct piece *piece, size_t size)
{
	if (piece->ordinary)
		free_contig_range(page_to_pfn(piece->page), size >> PAGE_SHIFT);
	else
		dma_free_pages(&device->dev, size, piece->page, piece->dma, DMA_BIDIRECTIONAL);
}

static int mem_alloc(struct tee_shm_pool *p, struct tee_shm *shm, size_t size, size_t align)
{
	struct piece *piece;
	int ret = -ENOMEM;

	if (task_tgid_nr(current) != owner || (shm->flags & TEE_SHM_PRIV))
		return original->alloc(p, shm, size, align);
	if (!size || size > LIMIT)
		return -EINVAL;
	size = PAGE_ALIGN(size);
	mutex_lock(&lock);
	piece = find(NULL);
	if (!piece || !try_module_get(THIS_MODULE))
		goto out;
	if (!take(piece, size))
		goto put;
	shm->paddr = page_to_phys(piece->page);
	shm->kaddr = page_address(piece->page);
	shm->size = size;
	ret = qcom_tzmem_shm_bridge_create(shm->paddr, size, &shm->sec_world_id);
	if (ret) {
		give(piece, size);
		shm->kaddr = NULL;
		goto put;
	}
	piece->shm = shm;
	if (size > SZ_1M)
		pr_info("piano_fp_mem: %zu bytes from %s memory\n", size, piece->ordinary ? "ordinary" : "the contiguous");
	goto out;
put:
	module_put(THIS_MODULE);
out:
	mutex_unlock(&lock);
	if (ret)
		pr_err("piano_fp_mem: %zu bytes: %d\n", size, ret);
	return ret;
}

static void mem_free(struct tee_shm_pool *p, struct tee_shm *shm)
{
	struct piece *piece;

	mutex_lock(&lock);
	piece = find(shm);
	if (piece) {
		qcom_tzmem_shm_bridge_delete(shm->sec_world_id);
		memzero_explicit(shm->kaddr, shm->size);
		give(piece, shm->size);
		shm->kaddr = NULL;
		piece->shm = NULL;
		module_put(THIS_MODULE);
	}
	mutex_unlock(&lock);
	if (!piece)
		original->free(p, shm);
}

static void mem_destroy(struct tee_shm_pool *p)
{
	original->destroy_pool(p);   /* cannot come while CONTEXT is open */
}

static const struct tee_shm_pool_ops ours = {
	.alloc = mem_alloc,
	.free = mem_free,
	.destroy_pool = mem_destroy,
};

static int is_qtee(struct tee_ioctl_version_data *version, const void *unused)
{
	return version->impl_id == TEE_IMPL_ID_QTEE;
}

static int __init piano_fp_mem_init(void)
{
	int ret;

	if (owner <= 0)
		return -EINVAL;
	device = platform_device_register_simple("piano_fp_mem", PLATFORM_DEVID_NONE, NULL, 0);
	if (IS_ERR(device))
		return PTR_ERR(device);
	ret = dma_set_mask_and_coherent(&device->dev, DMA_BIT_MASK(32));
	if (ret)
		goto fail;
	context = tee_client_open_context(NULL, is_qtee, NULL, NULL);
	if (IS_ERR(context)) {
		ret = PTR_ERR(context);
		goto fail;
	}
	pool = context->teedev->pool;
	original = pool->ops;
	smp_store_release(&pool->ops, &ours);
	pr_info("piano_fp_mem: serves process %d\n", owner);
	return 0;
fail:
	platform_device_unregister(device);
	return ret;
}

static void __exit piano_fp_mem_exit(void)
{
	smp_store_release(&pool->ops, original);
	msleep(100);   /* a call that had read the table is through mem_alloc's or mem_free's few instructions here */
	tee_client_close_context(context);
	platform_device_unregister(device);
	pr_info("piano_fp_mem: the driver's own pool is back\n");
}

module_init(piano_fp_mem_init);
module_exit(piano_fp_mem_exit);
MODULE_DESCRIPTION("Large shared memory below 4 GB for one QTEE client, while loaded");
MODULE_LICENSE("GPL");
