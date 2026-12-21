// SPDX-License-Identifier: GPL-2.0
/*
 * DMABUF System heap exporter
 *
 * Copyright (C) 2011 Google, Inc.
 * Copyright (C) 2019 Linaro Ltd.
 */

#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/dma-heap.h>
#include <linux/err.h>
#include <linux/highmem.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/sched/signal.h>
#include <asm/page.h>

#include "heap-helpers.h"

struct dma_heap *sys_heap;
struct dma_heap *sys_uncached_heap;
struct dma_heap *sys_dma32_heap;
struct dma_heap *sys_uncached_dma32_heap;

static void system_heap_free(struct heap_helper_buffer *buffer)
{
	pgoff_t pg;

	for (pg = 0; pg < buffer->pagecount; pg++)
		__free_page(buffer->pages[pg]);
	kfree(buffer->pages);
	kfree(buffer);
}

static int system_heap_do_allocate(struct dma_heap *heap,
				   unsigned long len,
				   unsigned long fd_flags,
				   unsigned long heap_flags,
				   bool uncached,
				   bool dma32)
{
	struct heap_helper_buffer *helper_buffer;
	struct dma_buf *dmabuf;
	gfp_t gfp_flags = GFP_KERNEL | __GFP_ZERO;
	int ret = -ENOMEM;
	pgoff_t pg;

	if (dma32)
		gfp_flags |= GFP_DMA32;

	helper_buffer = kzalloc(sizeof(*helper_buffer), GFP_KERNEL);
	if (!helper_buffer)
		return -ENOMEM;

	init_heap_helper_buffer(helper_buffer, system_heap_free);
	helper_buffer->heap = heap;
	helper_buffer->size = len;
	helper_buffer->uncached = uncached;

	helper_buffer->pagecount = len / PAGE_SIZE;
	helper_buffer->pages = kmalloc_array(helper_buffer->pagecount,
					     sizeof(*helper_buffer->pages),
					     GFP_KERNEL);
	if (!helper_buffer->pages) {
		ret = -ENOMEM;
		goto err0;
	}

	for (pg = 0; pg < helper_buffer->pagecount; pg++) {
		/*
		 * Avoid trying to allocate memory if the process
		 * has been killed by by SIGKILL
		 */
		if (fatal_signal_pending(current))
			goto err1;

		helper_buffer->pages[pg] = alloc_page(gfp_flags);
		if (!helper_buffer->pages[pg])
			goto err1;
	}

	if (uncached) {
		struct sg_table table;
		struct device *dev = dma_heap_get_dev(heap);

		ret = sg_alloc_table_from_pages(&table, helper_buffer->pages,
						helper_buffer->pagecount, 0,
						helper_buffer->pagecount << PAGE_SHIFT,
						GFP_KERNEL);
		if (ret)
			goto err1;

		/*
		 * Clean and invalidate the linear-mapped pages from CPU D-cache
		 * after __GFP_ZERO so no dirty cache lines remain before
		 * non-cacheable/write-combine mappings and DMA use them.
		 */
		ret = dma_map_sgtable(dev, &table, DMA_BIDIRECTIONAL, 0);
		if (ret) {
			sg_free_table(&table);
			goto err1;
		}
		dma_unmap_sgtable(dev, &table, DMA_BIDIRECTIONAL, 0);
		sg_free_table(&table);
	}

	/* create the dmabuf */
	dmabuf = heap_helper_export_dmabuf(helper_buffer, fd_flags);
	if (IS_ERR(dmabuf)) {
		ret = PTR_ERR(dmabuf);
		goto err1;
	}

	helper_buffer->dmabuf = dmabuf;

	ret = dma_buf_fd(dmabuf, fd_flags);
	if (ret < 0) {
		dma_buf_put(dmabuf);
		/* just return, as put will call release and that will free */
		return ret;
	}

	return ret;

err1:
	while (pg > 0)
		__free_page(helper_buffer->pages[--pg]);
	kfree(helper_buffer->pages);
err0:
	kfree(helper_buffer);

	return ret;
}

static int system_heap_allocate(struct dma_heap *heap,
				unsigned long len,
				unsigned long fd_flags,
				unsigned long heap_flags)
{
	return system_heap_do_allocate(heap, len, fd_flags, heap_flags,
				       false, false);
}

static int system_uncached_heap_allocate(struct dma_heap *heap,
					 unsigned long len,
					 unsigned long fd_flags,
					 unsigned long heap_flags)
{
	return system_heap_do_allocate(heap, len, fd_flags, heap_flags,
				       true, false);
}

static int system_dma32_heap_allocate(struct dma_heap *heap,
				      unsigned long len,
				      unsigned long fd_flags,
				      unsigned long heap_flags)
{
	return system_heap_do_allocate(heap, len, fd_flags, heap_flags,
				       false, true);
}

static int system_uncached_dma32_heap_allocate(struct dma_heap *heap,
					       unsigned long len,
					       unsigned long fd_flags,
					       unsigned long heap_flags)
{
	return system_heap_do_allocate(heap, len, fd_flags, heap_flags,
				       true, true);
}

static const struct dma_heap_ops system_heap_ops = {
	.allocate = system_heap_allocate,
};

static const struct dma_heap_ops system_uncached_heap_ops = {
	.allocate = system_uncached_heap_allocate,
};

static const struct dma_heap_ops system_dma32_heap_ops = {
	.allocate = system_dma32_heap_allocate,
};

static const struct dma_heap_ops system_uncached_dma32_heap_ops = {
	.allocate = system_uncached_dma32_heap_allocate,
};

static int system_heap_create(void)
{
	struct dma_heap_export_info exp_info;

	exp_info.name = "system";
	exp_info.ops = &system_heap_ops;
	exp_info.priv = NULL;

	sys_heap = dma_heap_add(&exp_info);
	if (IS_ERR(sys_heap))
		return PTR_ERR(sys_heap);
	dma_coerce_mask_and_coherent(dma_heap_get_dev(sys_heap),
				     DMA_BIT_MASK(64));

	exp_info.name = "system-uncached";
	exp_info.ops = &system_uncached_heap_ops;
	exp_info.priv = NULL;

	sys_uncached_heap = dma_heap_add(&exp_info);
	if (IS_ERR(sys_uncached_heap))
		return PTR_ERR(sys_uncached_heap);
	dma_coerce_mask_and_coherent(dma_heap_get_dev(sys_uncached_heap),
				     DMA_BIT_MASK(64));

	exp_info.name = "system-dma32";
	exp_info.ops = &system_dma32_heap_ops;
	exp_info.priv = NULL;

	sys_dma32_heap = dma_heap_add(&exp_info);
	if (IS_ERR(sys_dma32_heap))
		return PTR_ERR(sys_dma32_heap);
	dma_coerce_mask_and_coherent(dma_heap_get_dev(sys_dma32_heap),
				     DMA_BIT_MASK(32));

	exp_info.name = "system-uncached-dma32";
	exp_info.ops = &system_uncached_dma32_heap_ops;
	exp_info.priv = NULL;

	sys_uncached_dma32_heap = dma_heap_add(&exp_info);
	if (IS_ERR(sys_uncached_dma32_heap))
		return PTR_ERR(sys_uncached_dma32_heap);
	dma_coerce_mask_and_coherent(dma_heap_get_dev(sys_uncached_dma32_heap),
				     DMA_BIT_MASK(32));

	return 0;
}
module_init(system_heap_create);
MODULE_LICENSE("GPL v2");
